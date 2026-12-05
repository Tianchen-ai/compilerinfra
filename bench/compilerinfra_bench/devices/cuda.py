"""CUDA device timing adapter: CUDA Graph event nodes, batched stream events, and L2 cache flush."""

from __future__ import annotations

from contextlib import contextmanager
from dataclasses import replace
import gc
import os
from pathlib import Path
import shutil
import subprocess
import time
from typing import Any, Callable

import numpy as np

from ..timing import _measure_python, budget_counts, reset_call, synchronize_call
from . import DeviceAdapter


def cuda_event_batch(
    call: Any,
    count: int,
    before: Callable[[], None],
    torch_mod: Any,
) -> list[float]:
    starts = [torch_mod.cuda.Event(enable_timing=True) for _ in range(count)]
    ends = [torch_mod.cuda.Event(enable_timing=True) for _ in range(count)]
    for begin, end in zip(starts, ends):
        before()
        begin.record()
        call.launch()
        end.record()
    synchronize_call(call)
    return [begin.elapsed_time(end) for begin, end in zip(starts, ends)]


_CUDA_FLUSH_BUFFERS: dict[Any, Any] = {}


def _cuda_l2_flush_buffer(torch_mod: Any, device: Any) -> tuple[Any, int]:
    dev = torch_mod.device(device)
    if getattr(dev, "index", None) is None and hasattr(torch_mod.cuda, "current_device"):
        dev = torch_mod.device("cuda", torch_mod.cuda.current_device())
    properties = torch_mod.cuda.get_device_properties(dev)
    l2_bytes = int(
        getattr(properties, "L2_cache_size", 0)
        or getattr(properties, "l2_cache_size", 0)
        or 0
    )
    size = max(256 * 1024 * 1024, 2 * l2_bytes)
    words = (size + 3) // 4
    cache = _CUDA_FLUSH_BUFFERS.get(dev)
    if cache is None or cache.numel() < words:
        cache = torch_mod.empty(words, dtype=torch_mod.int32, device=dev)
        _CUDA_FLUSH_BUFFERS[dev] = cache
    return cache, l2_bytes


def _cuda_flush(torch_mod: Any, call: Any, settings: Any) -> Callable[[], Any]:
    if getattr(settings, "cache", "flush") == "warm":
        call.metadata["cache_policy"] = "warm"
        return lambda: None
    cache, l2_bytes = _cuda_l2_flush_buffer(torch_mod, call.device)
    call.metadata.update(
        cache_policy="flush_l2",
        cache_bytes=cache.numel() * 4,
        l2_cache_bytes=l2_bytes,
    )
    return cache.zero_


def _measure_graph(call: Any, settings: Any, flush: Callable[[], Any], torch_mod: Any) -> list[float]:
    stream = torch_mod.cuda.Stream(device=call.device)
    stream.wait_stream(torch_mod.cuda.current_stream(call.device))
    with torch_mod.cuda.stream(stream):
        reset_call(call)
        call.launch()
    stream.synchronize()
    begin = torch_mod.cuda.Event(enable_timing=True, external=True)
    end = torch_mod.cuda.Event(enable_timing=True, external=True)
    graph = torch_mod.cuda.CUDAGraph()
    try:
        with torch_mod.cuda.stream(stream):
            reset_call(call)
        stream.synchronize()
        with torch_mod.cuda.graph(graph, stream=stream):
            begin.record()
            call.launch()
            end.record()
    except Exception as error:
        raise RuntimeError(
            "CUDA Graph capture failed; use a capture-compatible prepared operator, "
            "or explicitly select --timing cuda_event for stream-event timing. "
            f"{type(error).__name__}: {error}"
        ) from error

    call.metadata.update(timing_boundary="graph_event_nodes", graph_calls_per_replay=1)

    def replay() -> None:
        with torch_mod.cuda.stream(stream):
            reset_call(call)
            flush()
            graph.replay()
        end.synchronize()

    replay()
    estimate = 1.0
    if settings.samples is None or settings.warmup is None:
        started = time.perf_counter_ns()
        for _ in range(5):
            replay()
        estimate = (time.perf_counter_ns() - started) / 5e6
    warmup, samples = budget_counts(settings, estimate)
    for _ in range(warmup):
        replay()
    values = []
    for _ in range(samples):
        replay()
        values.append(begin.elapsed_time(end))
    call.metadata.update(warmup_iterations=warmup, sample_count=samples)
    return values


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


def _probe_cuda_peers(device: str) -> dict[str, Any] | None:
    smi = shutil.which("nvidia-smi")
    if not smi:
        return None
    try:
        import torch

        props = torch.cuda.get_device_properties(device)
        target_id = f"GPU-{props.uuid}" if getattr(props, "uuid", None) else str(torch.cuda.current_device())
        util_out = subprocess.check_output(
            [smi, "-i", target_id, "--query-gpu=utilization.gpu", "--format=csv,noheader,nounits"],
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=2,
        ).strip()
        gpu_util = int(util_out.splitlines()[0].strip()) if util_out and util_out.splitlines()[0].strip().isdigit() else 0
        pmon_out = subprocess.check_output(
            [smi, "pmon", "-i", target_id, "-c", "1"],
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=2,
        )
        self_pid = os.getpid()
        peers: dict[int, dict[str, Any]] = {}
        for line in pmon_out.splitlines():
            stripped = line.strip()
            if not stripped or stripped.startswith("#"):
                continue
            parts = stripped.split()
            if len(parts) < 3 or not parts[1].isdigit():
                continue
            pid = int(parts[1])
            ptype = parts[2]
            # Filter strictly to pure compute ('C') contexts, excluding X11/Wayland/NVENC ('G'/'C+G').
            if pid == self_pid or ptype != "C":
                continue
            cmd = parts[-1] if len(parts) >= 9 else "unknown"
            sm_pct = int(parts[3]) if len(parts) > 3 and parts[3].isdigit() else None
            peers[pid] = {"cmd": cmd, "sm_pct": sm_pct, "ticks": _read_pid_ticks(pid)}
        clk_tck = int(os.sysconf("SC_CLK_TCK")) if hasattr(os, "sysconf") else 100
        return {
            "target_id": target_id,
            "gpu_util": gpu_util,
            "peers": peers,
            "clk_tck": max(clk_tck, 1),
            "t0": time.perf_counter(),
        }
    except Exception:
        return None


class CudaDeviceAdapter(DeviceAdapter):
    def timer_floor_us(self, device: str, method: str) -> float | None:
        if method in ("cuda_event", "cuda_graph"):
            # cudaEventElapsedTime measures the interval between the two
            # events (including in-graph event nodes) to about 0.5 us.
            return 0.5
        return super().timer_floor_us(device, method)

    kind = "cuda"
    exclusive_methods = ("cuda_graph", "cuda_event")
    default_operator_method = "cuda_graph"

    def begin_occupancy_probe(self, device: str) -> dict[str, Any] | None:
        return _probe_cuda_peers(device)

    def end_occupancy_probe(self, device: str, snapshot: dict[str, Any] | None) -> dict[str, Any]:
        limitation = (
            "GeForce drivers report '-' for per-process pmon SM% and card utilization is a ~1s rolling average "
            "including this process's own first_call/measurement; CUDA occupancy contention tracks pure-compute ('C') peer PID activity."
        )
        if not snapshot:
            return {"warn": False, "limitations": limitation}
        after = _probe_cuda_peers(device)
        if not after:
            return {"warn": False, "limitations": limitation}
        wall_s = max(float(after["t0"]) - float(snapshot["t0"]), 1e-6)
        wall_ticks = max(wall_s * int(snapshot["clk_tck"]), 1.0)
        before_peers: dict[int, dict[str, Any]] = snapshot["peers"]
        after_peers: dict[int, dict[str, Any]] = after["peers"]
        active_peers: list[str] = []
        for pid, info in after_peers.items():
            if info.get("sm_pct") is not None and info["sm_pct"] >= 10:
                active_peers.append(f"pid={pid}({info['cmd']},sm={info['sm_pct']}%)")
                continue
            if pid not in before_peers:
                active_peers.append(f"pid={pid}({info['cmd']},new_compute_context)")
                continue
            t_before = before_peers[pid].get("ticks")
            t_after = info.get("ticks")
            if isinstance(t_before, int) and isinstance(t_after, int):
                dt = max(0, t_after - t_before)
                if dt >= 3 and (dt / wall_ticks) >= 0.10:
                    active_peers.append(f"pid={pid}({info['cmd']},cpu_ticks={dt})")
        return {
            "warn": bool(active_peers),
            "gpu_util_before": snapshot["gpu_util"],
            "gpu_util_after": after["gpu_util"],
            "peer_compute_pids": sorted(after_peers),
            "active_peers": active_peers,
            "limitations": limitation,
            "reason": ("active peer CUDA compute process: " + ", ".join(active_peers)) if active_peers else "",
        }

    @contextmanager
    def enter_window(self, device: str):
        collecting = gc.isenabled()
        if collecting:
            gc.collect()
            gc.disable()
        try:
            yield
        finally:
            if collecting:
                gc.enable()

    def synchronize(self, call: Any) -> None:
        import torch

        torch.cuda.synchronize(call.device)

    def handles_python_method(self, method: str) -> bool:
        return method in ("cuda_graph", "cuda_event", "host")

    def measure_call(self, call: Any, settings: Any, method: str) -> tuple[list[float], str]:
        import torch

        with torch.cuda.device(call.device):
            flush = _cuda_flush(torch, call, settings)
            if method == "cuda_graph":
                values = _measure_graph(call, settings, flush, torch)
            elif method == "cuda_event":
                call.metadata["timing_boundary"] = "stream_events"
                values = _measure_python(
                    call,
                    replace(settings, method=method),
                    flush,
                    batch_override=lambda count, before: cuda_event_batch(call, count, before, torch),
                )
            else:
                call.metadata["timing_boundary"] = "python_entry_to_completion"
                values = _measure_python(call, replace(settings, method=method), flush)
        return values, method

    def describe_device(self, device: str) -> dict[str, Any]:
        import torch

        props = torch.cuda.get_device_properties(device)
        return {
            "device_name": props.name,
            "compute_capability": [props.major, props.minor],
            "torch_version": torch.__version__,
        }

    def runtime_provenance(self, device: str) -> dict[str, dict[str, Any]]:
        import torch

        out: dict[str, dict[str, Any]] = {
            "torch": {
                "version": str(torch.__version__),
                "cuda_version": str(getattr(torch.version, "cuda", "") or ""),
                "path": str(Path(torch.__file__).resolve()),
            }
        }
        try:
            rt_ver = torch.cuda.cudart().cudaRuntimeGetVersion()
            out["cuda_runtime"] = {"version": str(rt_ver)}
        except Exception:
            pass
        return out

    def transfer_to_device(self, value: Any, device: str) -> Any:
        import torch

        if isinstance(value, np.ndarray):
            return torch.from_numpy(value).to(device)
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
        device: str = "cuda:0",
        warmup: int = 1,
        samples: int = 9,
    ) -> list[float]:
        import torch

        with torch.cuda.device(device):
            for _ in range(warmup):
                fn()
            torch.cuda.synchronize()
            stream = torch.cuda.Stream()
            start = torch.cuda.Event(enable_timing=True, external=True)
            stop = torch.cuda.Event(enable_timing=True, external=True)
            graph = torch.cuda.CUDAGraph()
            with torch.cuda.graph(graph, stream=stream):
                start.record()
                fn()
                stop.record()
            ns = []
            for _ in range(samples):
                graph.replay()
                torch.cuda.synchronize()
                ns.append(start.elapsed_time(stop) * 1e6)
            return ns


ADAPTER = CudaDeviceAdapter()
