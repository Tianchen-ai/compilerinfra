"""Cambricon MLU device timing adapter: CNRT notifier intervals, L2 cache flush, stream sync, and tensor transfer."""

from __future__ import annotations

from contextlib import contextmanager
from functools import lru_cache
import ctypes as C
import os
from pathlib import Path
import re
import shutil
import subprocess
import time
from types import SimpleNamespace
from typing import Any, Callable
import warnings

import numpy as np

from . import DeviceAdapter, _UNSET, map_leaves


_MLU_FLUSH_BUFFERS: dict[Any, Any] = {}


def _mlu_l2_flush_buffer(torch_mod: Any, device: Any) -> tuple[Any, int]:
    dev = torch_mod.device(device)
    if getattr(dev, "index", None) is None and hasattr(torch_mod.mlu, "current_device"):
        dev = torch_mod.device("mlu", torch_mod.mlu.current_device())
    l2_bytes = 0
    try:
        props = torch_mod.mlu.get_device_properties(dev)
        l2_bytes = int(
            getattr(props, "L2_cache_size", 0)
            or getattr(props, "l2_cache_size", 0)
            or 0
        )
    except Exception:
        l2_bytes = 0
    size = max(256 * 1024 * 1024, 2 * l2_bytes)
    words = (size + 3) // 4
    cache = _MLU_FLUSH_BUFFERS.get(dev)
    if cache is None or cache.numel() < words:
        cache = torch_mod.empty(words, dtype=torch_mod.int32, device=dev)
        _MLU_FLUSH_BUFFERS[dev] = cache
    return cache, l2_bytes


def _mlu_flush(torch_mod: Any, call: Any, stream: Any, settings: Any) -> Callable[[], Any] | None:
    if getattr(settings, "cache", "flush") == "warm":
        call.metadata["cache_policy"] = "warm"
        return None
    cache, l2_bytes = _mlu_l2_flush_buffer(torch_mod, call.device)
    call.metadata.update(
        cache_policy="flush_l2",
        cache_bytes=cache.numel() * 4,
        l2_cache_bytes=l2_bytes,
    )

    def _clear() -> None:
        with torch_mod.mlu.stream(stream):
            cache.zero_()

    return _clear


def _load_cnrt() -> C.CDLL:
    neuware = os.environ.get("NEUWARE_HOME")
    if neuware:
        candidate = os.path.join(neuware, "lib64", "libcnrt.so")
        if os.path.isfile(candidate):
            return C.CDLL(candidate)
    return C.CDLL("libcnrt.so")


def cnrt_timer(
    launch: Callable[[], Any],
    stream: Any,
    settings: Any,
    reset: Callable[[], None] | None = None,
    flush: Callable[[], Any] | None = None,
) -> list[float]:
    lib = _load_cnrt()
    raw_handle = getattr(stream, "mlu_stream", getattr(stream, "handle", stream))
    stream_ptr = raw_handle if isinstance(raw_handle, C.c_void_p) else C.c_void_p(raw_handle)

    def invoke(name: str, *args: Any) -> None:
        status = getattr(lib, name)(*args)
        if status:
            raise RuntimeError(f"{name}: CNRT status {status}")

    marks = []
    try:
        for _ in range(2):
            ev = C.c_void_p()
            invoke("cnrtNotifierCreate", C.byref(ev))
            marks.append(ev)
        for _ in range(settings.warmup):
            if reset is not None:
                reset()
            launch()
        stream.synchronize()
        samples = []
        for _ in range(settings.samples):
            if reset is not None:
                reset()
            if flush is not None:
                flush()
            invoke("cnrtPlaceNotifier", marks[0], stream_ptr)
            launch()
            invoke("cnrtPlaceNotifier", marks[1], stream_ptr)
            stream.synchronize()
            us = C.c_float()
            invoke("cnrtNotifierDuration", *marks, C.byref(us))
            samples.append(us.value / 1000.0)
        return samples
    finally:
        for mark in marks:
            invoke("cnrtNotifierDestroy", mark)


def _read_pid_ticks(pid: int) -> int | None:
    try:
        with open(f"/proc/{pid}/stat", "rb") as f:
            raw = f.read()
        rparen = raw.rfind(b")")
        if rparen < 0:
            return None
        fields = raw[rparen + 2 :].split()
        return int(fields[11]) + int(fields[12])
    except Exception:
        return None


def _probe_mlu_peers(device: str) -> dict[str, Any] | None:
    cnmon = shutil.which("cnmon") or "/usr/local/neuware/bin/cnmon"
    if not os.path.isfile(cnmon):
        return None
    try:
        local_idx = int(device.split(":")[-1]) if ":" in device and device.split(":")[-1].isdigit() else 0
        vis = os.environ.get("MLU_VISIBLE_DEVICES", "").strip()
        if vis:
            vis_list = [int(x) for x in vis.split(",") if x.strip().isdigit()]
            card = vis_list[local_idx] if local_idx < len(vis_list) else local_idx
        else:
            card = local_idx
        out = subprocess.check_output([cnmon, "info", "-c", str(card), "-u"], stderr=subprocess.DEVNULL, text=True, timeout=2)
        m_avg = re.search(r"MLU Average\s*:\s*(\d+)\s*%", out)
        mlu_util = int(m_avg.group(1)) if m_avg else 0
        self_pid = os.getpid()
        peers: dict[int, int | None] = {}
        for m_pid in re.finditer(r"PID\s*:\s*(\d+)", out):
            pid = int(m_pid.group(1))
            if pid != self_pid:
                peers[pid] = _read_pid_ticks(pid)
        clk_tck = int(os.sysconf("SC_CLK_TCK")) if hasattr(os, "sysconf") else 100
        return {
            "card": card,
            "mlu_util": mlu_util,
            "peers": peers,
            "clk_tck": max(clk_tck, 1),
            "t0": time.perf_counter(),
        }
    except Exception:
        return None


class MluDeviceAdapter(DeviceAdapter):
    @lru_cache(maxsize=None)
    def timer_floor_us(self, device: str, method: str) -> float | None:
        if method != "cnrt_notifier":
            return super().timer_floor_us(device, method)
        # cnrtNotifierDuration counts kernel execution only: even a long
        # host delay between empty notifiers reads zero. Sample distinct
        # device durations to estimate the smallest observable timer step.
        import torch
        with torch.mlu.device(device):
            buf = torch.empty(1 << 18, device=device, dtype=torch.float32)
            stream = torch.mlu.current_stream(device)
            samples = {0.0}
            for size in (1, 1 << 13, 1 << 16, buf.numel()):
                times = cnrt_timer(buf[:size].zero_, stream, SimpleNamespace(warmup=1, samples=5))
                samples.update(ms * 1000 for ms in times)
        ordered = sorted(samples)
        return min((b - a for a, b in zip(ordered, ordered[1:])), default=None)

    kind = "mlu"
    exclusive_methods = ()
    default_operator_method = None

    @contextmanager
    def enter_window(self, device: str):
        with warnings.catch_warnings():
            warnings.filterwarnings(
                "error",
                message=r".*not currently supported on the MLU backend and will fall back to run on the CPU.*",
                category=UserWarning,
            )
            warnings.filterwarnings(
                "error",
                message=r".*does not support bfloat16 compilation natively, skipping.*",
                category=UserWarning,
            )
            yield

    def begin_occupancy_probe(self, device: str) -> dict[str, Any] | None:
        return _probe_mlu_peers(device)

    def end_occupancy_probe(self, device: str, snapshot: dict[str, Any] | None) -> dict[str, Any]:
        limitation = (
            "cnmon reports ~1s rolling card-level MLU utilization (including this process's own first_call/measurement) "
            "without per-process IPU%; MLU occupancy contention tracks peer context PID activity."
        )
        if not snapshot:
            return {"warn": False, "limitations": limitation}
        after = _probe_mlu_peers(device)
        if not after:
            return {"warn": False, "limitations": limitation}
        wall_s = max(float(after["t0"]) - float(snapshot["t0"]), 1e-6)
        wall_ticks = max(wall_s * int(snapshot["clk_tck"]), 1.0)
        before_peers: dict[int, int | None] = snapshot["peers"]
        after_peers: dict[int, int | None] = after["peers"]
        active_peers: list[str] = []
        for pid, t_after in after_peers.items():
            if pid not in before_peers:
                active_peers.append(f"pid={pid}(new_mlu_context)")
                continue
            t_before = before_peers[pid]
            if isinstance(t_before, int) and isinstance(t_after, int):
                dt = max(0, t_after - t_before)
                if dt >= 3 and (dt / wall_ticks) >= 0.10:
                    active_peers.append(f"pid={pid}(cpu_ticks={dt})")
        return {
            "warn": bool(active_peers),
            "card": after["card"],
            "mlu_util_before": snapshot["mlu_util"],
            "mlu_util_after": after["mlu_util"],
            "peer_mlu_pids": sorted(after_peers),
            "active_peers": active_peers,
            "limitations": limitation,
            "reason": ("active peer MLU process: " + ", ".join(active_peers)) if active_peers else "",
        }

    def supports_prebound_dtype(self, dtype: str) -> bool:
        return dtype != "f8e4m3fn"

    def runtime_provenance(self, device: str) -> dict[str, dict[str, Any]]:
        import torch
        import torch_mlu

        out: dict[str, dict[str, Any]] = {
            "torch": {
                "version": str(torch.__version__),
                "path": str(Path(torch.__file__).resolve()),
            },
            "torch_mlu": {
                "version": str(getattr(torch_mlu, "__version__", "loaded")),
                "path": str(Path(torch_mlu.__file__).resolve()),
            },
        }
        try:
            lib = _load_cnrt()
            cnrt_info: dict[str, Any] = {"available": True}
            if getattr(lib, "_name", None) and os.path.isfile(lib._name):
                cnrt_info["path"] = str(Path(lib._name).resolve())
            out["cnrt"] = cnrt_info
        except Exception as exc:
            out["cnrt"] = {"available": False, "error": str(exc)}
        return out

    def synchronize(self, call: Any) -> None:
        import torch
        import torch_mlu  # noqa: F401

        torch.mlu.synchronize(call.device)

    def attach_call(
        self,
        call: Any,
        *,
        native_source: Any = None,
        work_dir: Path | str | None = None,
        reset: Any = _UNSET,
    ) -> Any:
        import torch
        import torch_mlu  # noqa: F401

        stream = torch.mlu.current_stream(call.device)
        if call.synchronize is None:
            call.synchronize = stream.synchronize
        if call.native_measure is None:
            restore = call.reset if reset is _UNSET else reset

            def _measure(settings: Any) -> list[float]:
                with torch.mlu.device(call.device):
                    flush_fn = _mlu_flush(torch, call, stream, settings)
                    return cnrt_timer(
                        call.launch,
                        stream,
                        settings,
                        reset=restore,
                        flush=flush_fn,
                    )

            call.native_measure = _measure
            call.timing = "cnrt_notifier"
        orig_res = call.result
        call.result = lambda: map_leaves(
            orig_res(), lambda v: v.cpu() if hasattr(v, "cpu") else v
        )
        return call

    def transfer_to_device(self, value: Any, device: str) -> Any:
        import torch
        import torch_mlu  # noqa: F401

        if isinstance(value, np.ndarray):
            return torch.from_numpy(value).to(device)
        if isinstance(value, torch.Tensor):
            if value.dtype == getattr(torch, "float8_e4m3fn", None):
                return value.view(torch.uint8).to(device).view(torch.float8_e4m3fn)
            return value.to(device)
        if hasattr(value, "to"):
            return value.to(device)
        return value

    def transfer_to_host(self, value: Any, *, to_numpy: bool = False) -> Any:
        if hasattr(value, "detach") and hasattr(value, "cpu"):
            cpu_val = value.detach().cpu()
            return cpu_val.numpy() if to_numpy else cpu_val
        return value

    def time_microbenchmark(
        self,
        fn: Callable[[], Any],
        *,
        device: str = "mlu:0",
        warmup: int = 3,
        samples: int = 9,
    ) -> list[float]:
        import torch
        import torch_mlu  # noqa: F401

        stream = torch.mlu.current_stream(device)
        ms_samples = cnrt_timer(fn, stream, SimpleNamespace(warmup=warmup, samples=samples))
        return [v * 1e6 for v in ms_samples]


ADAPTER = MluDeviceAdapter()
