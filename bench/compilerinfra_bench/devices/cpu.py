"""CPU device timing adapter: C ABI NativeSequence, 64 MiB cache flush, and monotonic timers."""

from __future__ import annotations

import ctypes as ct
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Any, Callable

import numpy as np

from ..provenance import command_version
from . import DeviceAdapter, _UNSET


_MIN_INTERVAL_MS = 0.05
_MAX_REPEAT = 65536


def _run_interval(run: Callable[..., float], repeat: int, supports_repeat: bool) -> tuple[float, float]:
    if supports_repeat:
        per_call = float(run(repeat))
        return per_call, per_call * repeat
    if repeat == 1:
        per_call = float(run())
        return per_call, per_call
    begin = time.perf_counter()
    for _ in range(repeat):
        run()
    total = (time.perf_counter() - begin) * 1000.0
    return total / repeat, total


def _save_repeat(owner: Any, repeat: int) -> None:
    if owner is None:
        return
    try:
        owner._calibrated_repeat = repeat
    except AttributeError:
        pass


def _sample(
    run: Callable[..., float],
    settings: Any,
    restore: Callable[[], None] | None = None,
    *,
    metadata: dict[str, Any] | None = None,
    idempotent: bool | None = None,
    supports_repeat: bool = False,
    owner: Any = None,
) -> list[float]:
    if idempotent is None:
        idempotent = restore is None
    restore_fn = restore if restore is not None else (lambda: None)
    if metadata is not None:
        metadata["cache_policy"] = "flush_cpu_64m" if settings.cache == "flush" else "warm"
    cache = np.empty(64 * 1024 * 1024, dtype=np.uint8) if settings.cache == "flush" else None
    repeat = (
        getattr(owner, "_calibrated_repeat", None)
        if (idempotent and owner is not None)
        else (None if idempotent else 1)
    )
    for _ in range(settings.warmup):
        restore_fn()
        _run_interval(run, repeat or 1, supports_repeat)

    values: list[float] = []
    for _ in range(settings.samples):
        if repeat is None:
            probe_repeat = 1
            while True:
                restore_fn()
                if cache is not None:
                    cache.fill(0)
                per_call, total = _run_interval(run, probe_repeat, supports_repeat)
                if total >= _MIN_INTERVAL_MS or probe_repeat >= _MAX_REPEAT:
                    repeat = probe_repeat
                    _save_repeat(owner, repeat)
                    break
                if total <= 0:
                    probe_repeat = min(_MAX_REPEAT, probe_repeat * 2)
                else:
                    probe_repeat = min(
                        _MAX_REPEAT,
                        max(probe_repeat * 2, int(_MIN_INTERVAL_MS / per_call) + 1),
                    )
        else:
            restore_fn()
            if cache is not None:
                cache.fill(0)
            per_call, _ = _run_interval(run, repeat, supports_repeat)
        values.append(per_call)

    if metadata is not None and repeat and repeat > 1:
        metadata["timer_repeat"] = repeat
    return values


def sample_native_call(
    run: Callable[[], float],
    settings: Any,
    restore: Callable[[], None] | None = None,
    *,
    metadata: dict[str, Any] | None = None,
) -> list[float]:
    return _sample(run, settings, restore, metadata=metadata)


def sample_timer(
    timer: Any,
    settings: Any,
    restore: Callable[[], None] | None = None,
    *,
    metadata: dict[str, Any] | None = None,
    idempotent: bool | None = None,
) -> list[float]:
    return _sample(
        timer.run,
        settings,
        restore,
        metadata=metadata,
        idempotent=idempotent,
        supports_repeat=bool(getattr(timer, "supports_repeat", False)),
        owner=timer,
    )


def _ctype_name(value: Any) -> str:
    names = {
        ct.c_void_p: "void*",
        ct.c_bool: "bool",
        ct.c_float: "float",
        ct.c_double: "double",
        ct.c_int8: "int8_t",
        ct.c_uint8: "uint8_t",
        ct.c_int16: "int16_t",
        ct.c_uint16: "uint16_t",
        ct.c_int32: "int32_t",
        ct.c_uint32: "uint32_t",
        ct.c_int64: "int64_t",
        ct.c_uint64: "uint64_t",
    }
    if value not in names:
        raise TypeError(f"unsupported native sequence ABI type: {value}")
    return names[value]


class _Call(ct.Structure):
    _fields_ = [
        ("function", ct.c_void_p),
        ("arguments", ct.POINTER(ct.c_void_p)),
        ("signature", ct.c_size_t),
        ("fill", ct.c_size_t),
    ]


class _Fill(ct.Structure):
    _fields_ = [
        ("data", ct.c_void_p),
        ("count", ct.c_size_t),
        ("width", ct.c_size_t),
        ("value", ct.c_ubyte * 8),
    ]


class NativeSequence:
    """Time a prepared sequence of C ABI kernels and fills in one native C++ steady_clock interval."""

    supports_repeat = True

    def __init__(self, calls: tuple[Any, ...] | list[Any], *, work_dir: Path | str | None = None) -> None:
        bindings = tuple(
            binding
            for call in calls
            for binding in (
                call.native_calls() if hasattr(call, "native_calls") else (call.native_call(),)
            )
        )
        fills = []
        signatures: list[tuple[str, tuple[str, ...]]] = []
        entries = []
        owners = []
        self.bindings = bindings
        self.arguments = {}
        self._calibrated_repeat: int | None = None
        for binding in bindings:
            if not hasattr(binding, "function"):
                if not (
                    isinstance(getattr(binding, "address", None), int)
                    and isinstance(getattr(binding, "count", None), int)
                    and binding.count >= 0
                    and isinstance(getattr(binding, "value", None), bytes)
                    and len(binding.value) in (1, 2, 4, 8)
                ):
                    raise TypeError("unknown native sequence entry")
                fills.append(
                    _Fill(
                        binding.address,
                        binding.count,
                        len(binding.value),
                        (ct.c_ubyte * 8)(*binding.value),
                    )
                )
                entries.append(_Call(None, None, 0, len(fills)))
                continue
            function = binding.function
            types = binding.argument_types
            result = getattr(binding, "return_type", None)
            signature = (_ctype_name(result) if result else "void", tuple(_ctype_name(t) for t in types))
            if signature not in signatures:
                signatures.append(signature)
            values = binding.arguments
            self.arguments[len(entries)] = values
            pointers = (ct.c_void_p * len(values))(*(ct.addressof(v) for v in values))
            owners.append((binding, values, pointers))
            entries.append(
                _Call(ct.cast(function, ct.c_void_p), pointers, signatures.index(signature), 0)
            )
        self.owners = owners
        self.calls = (_Call * len(entries))(*entries)
        self.fills = (_Fill * len(fills))(*fills)
        cases = []
        for index, (result, types) in enumerate(signatures):
            arguments = ", ".join(f"*static_cast<{t}*>(call.arguments[{i}])" for i, t in enumerate(types))
            invoke = f"reinterpret_cast<{result} (*)({', '.join(types)})>(call.function)({arguments})"
            statement = (
                invoke + ";"
                if result == "void"
                else f"if ((*status = {invoke})) {{ *failed = i; return 0; }}"
            )
            cases.append(f"case {index}: {statement} break;")
        source = (
            """#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
struct Call { void* function; void** arguments; size_t signature; size_t fill; };
struct Fill { void* data; size_t count; size_t width; unsigned char value[8]; };
template<size_t Width> void initialize(const Fill& fill) {
    auto* data = static_cast<unsigned char*>(fill.data);
    for (size_t i = 0; i < fill.count; ++i)
        std::memcpy(data + i * Width, fill.value, Width);
}
extern "C" double measure(Call* calls, size_t count, Fill* fills, size_t repeat, int32_t* status, size_t* failed) {
    if (repeat == 0) repeat = 1;
    auto begin = std::chrono::steady_clock::now();
    for (size_t rep = 0; rep < repeat; ++rep) {
        for (size_t i = 0; i < count; ++i) {
            const auto& call = calls[i];
            if (call.fill) {
                const auto& fill = fills[call.fill - 1];
                switch (fill.width) {
                case 1: initialize<1>(fill); break;
                case 2: initialize<2>(fill); break;
                case 4: initialize<4>(fill); break;
                case 8: initialize<8>(fill); break;
                }
                continue;
            }
            switch (call.signature) {
"""
            + "\n".join(cases)
            + """
            }
        }
    }
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count() / static_cast<double>(repeat);
}
"""
        )
        root = Path(work_dir) if work_dir is not None else Path(tempfile.gettempdir()) / "compilerinfra-bench-native"
        root.mkdir(parents=True, exist_ok=True)
        self.directory = path = Path(tempfile.mkdtemp(prefix="sequence-", dir=root))
        (path / "timer.cpp").write_text(source, encoding="utf-8")
        proc = subprocess.run(
            [
                *shlex.split(os.environ.get("CXX", "c++")),
                "-std=c++17",
                "-O2",
                "-shared",
                "-fPIC",
                str(path / "timer.cpp"),
                "-o",
                str(path / "timer.so"),
            ],
            capture_output=True,
            text=True,
        )
        if proc.returncode:
            (path / "compiler.log").write_text(proc.stdout + proc.stderr, encoding="utf-8")
            raise RuntimeError(f"native sequence timer compilation failed; see {path}: " + proc.stderr)
        self.library = ct.CDLL(str(path / "timer.so"))
        self.measure = self.library.measure
        self.measure.argtypes = [
            ct.POINTER(_Call),
            ct.c_size_t,
            ct.POINTER(_Fill),
            ct.c_size_t,
            ct.POINTER(ct.c_int32),
            ct.POINTER(ct.c_size_t),
        ]
        self.measure.restype = ct.c_double

    def run(self, repeat: int = 1) -> float:
        repeat = max(1, int(repeat))
        for binding in self.bindings:
            if hasattr(binding, "validate"):
                binding.validate()
        status, failed = ct.c_int32(), ct.c_size_t()
        elapsed = self.measure(
            self.calls,
            len(self.calls),
            self.fills,
            repeat,
            ct.byref(status),
            ct.byref(failed),
        )
        if status.value:
            self.bindings[failed.value].check_status(status.value, self.arguments[failed.value])
        for binding in self.bindings:
            if hasattr(binding, "complete"):
                binding.complete()
        return elapsed

    def close(self) -> None:
        self.measure = None
        self.library = None
        shutil.rmtree(self.directory, ignore_errors=True)


def _descendant_pids(root_pid: int) -> set[int]:
    """Return live descendant PIDs of `root_pid` via `/proc/<pid>/task/<tid>/children`."""
    found: set[int] = set()
    queue = [root_pid]
    while queue:
        cur = queue.pop()
        task_dir = f"/proc/{cur}/task"
        try:
            tids = os.listdir(task_dir)
        except OSError:
            continue
        for tid in tids:
            try:
                with open(f"{task_dir}/{tid}/children", "rb") as f:
                    tokens = f.read().split()
                for tok in tokens:
                    cpid = int(tok)
                    if cpid != root_pid and cpid not in found:
                        found.add(cpid)
                        queue.append(cpid)
            except (OSError, ValueError):
                continue
    return found


def _pid_tree_ticks(root_pid: int) -> int | None:
    total = 0
    pids = {root_pid, *_descendant_pids(root_pid)}
    read_any = False
    for pid in pids:
        try:
            with open(f"/proc/{pid}/stat", "rb") as f:
                raw = f.read()
            rparen = raw.rfind(b")")
            if rparen < 0:
                continue
            fields = raw[rparen + 2 :].split()
            # utime(14) + stime(15) + cutime(16) + cstime(17) -> 0-based after state(3): indices 11..14
            total += int(fields[11]) + int(fields[12]) + int(fields[13]) + int(fields[14])
            read_any = True
        except (OSError, ValueError, IndexError):
            continue
    return total if read_any else None


def _read_linux_cpu_ticks(cpus: set[int]) -> tuple[int, int, int] | None:
    """Return `(busy_ticks_on_cpus, idle_ticks_on_cpus, self_tree_ticks)` from `/proc`."""
    if not (os.path.isfile("/proc/stat") and os.path.isfile("/proc/self/stat")):
        return None
    try:
        busy = idle = 0
        with open("/proc/stat", "rb") as f:
            for line in f:
                if not line.startswith(b"cpu") or line.startswith(b"cpu "):
                    continue
                parts = line.split()
                cid = int(parts[0][3:])
                if cid in cpus:
                    vals = [int(x) for x in parts[1:]]
                    idle += vals[3] + (vals[4] if len(vals) > 4 else 0)
                    busy += vals[0] + vals[1] + vals[2] + sum(vals[5:8])
        self_ticks = _pid_tree_ticks(os.getpid())
        if self_ticks is None:
            return None
        return busy, idle, self_ticks
    except Exception:
        return None


def _has_dual_openmp_runtimes() -> bool:
    """Return True when both GNU (`libgomp`) and Intel/LLVM (`libiomp5`/`libomp`) OpenMP are mapped."""
    if not os.path.isfile("/proc/self/maps"):
        return False
    try:
        with open("/proc/self/maps", "r", encoding="utf-8", errors="replace") as f:
            maps = f.read()
        return "libgomp" in maps and ("libiomp5" in maps or "libomp." in maps)
    except OSError:
        return False


class CpuDeviceAdapter(DeviceAdapter):
    kind = "cpu"
    exclusive_methods = ()
    default_operator_method = None

    def quiesce_before_timing(self, device: str) -> None:
        if _has_dual_openmp_runtimes():
            raw_bt = os.environ.get("KMP_BLOCKTIME", "200").strip()
            block_ms = int(raw_bt) if raw_bt.isdigit() else 200
            if block_ms > 0:
                time.sleep(min(block_ms, 500) / 1000.0 + 0.02)

    def begin_occupancy_probe(self, device: str) -> dict[str, Any] | None:
        if not hasattr(os, "sched_getaffinity"):
            return None
        cpus = sorted(os.sched_getaffinity(0))
        ticks = _read_linux_cpu_ticks(set(cpus))
        if ticks is None:
            return None
        busy, idle, self_ticks = ticks
        clk_tck = int(os.sysconf("SC_CLK_TCK")) if hasattr(os, "sysconf") else 100
        return {
            "cpus": cpus,
            "busy_ticks": busy,
            "idle_ticks": idle,
            "self_ticks": self_ticks,
            "clk_tck": max(clk_tck, 1),
            "t0": time.perf_counter(),
        }

    def end_occupancy_probe(self, device: str, snapshot: dict[str, Any] | None) -> dict[str, Any]:
        if not snapshot:
            return {"warn": False}
        cpus = list(snapshot["cpus"])
        ticks = _read_linux_cpu_ticks(set(cpus))
        if ticks is None:
            return {"warn": False}
        t1 = time.perf_counter()
        busy1, _, self1 = ticks
        d_busy = max(0, busy1 - int(snapshot["busy_ticks"]))
        d_self = max(0, self1 - int(snapshot["self_ticks"]))
        d_ext = max(0, d_busy - d_self)
        wall_s = max(t1 - float(snapshot["t0"]), 1e-6)
        wall_ticks = max(wall_s * int(snapshot["clk_tck"]), 1.0)
        ext_core_equiv = d_ext / wall_ticks
        warn = bool(d_ext >= 3 and ext_core_equiv >= 0.25)
        core_desc = f"{cpus[0]}..{cpus[-1]}" if len(cpus) > 1 and cpus == list(range(cpus[0], cpus[-1] + 1)) else ",".join(map(str, cpus[:8]))
        return {
            "warn": warn,
            "cpus": cpus,
            "busy_ticks": d_busy,
            "self_ticks": d_self,
            "external_ticks": d_ext,
            "wall_ms": round(wall_s * 1000.0, 3),
            "external_core_equiv": round(ext_core_equiv, 4),
            "reason": (
                f"external processes on timed CPUs ({core_desc}) consumed {d_ext} ticks "
                f"({ext_core_equiv * 100:.1f}% of a core during {wall_s * 1000.0:.1f} ms)"
                if warn
                else ""
            ),
        }

    def attach_call(
        self,
        call: Any,
        *,
        native_source: Any = None,
        work_dir: Path | str | None = None,
        reset: Any = _UNSET,
    ) -> Any:
        if call.native_measure is not None:
            return call
        if reset is _UNSET:
            restore = call.reset
        else:
            restore = reset
        if native_source is not None and (
            hasattr(native_source, "native_call") or hasattr(native_source, "native_calls")
        ):
            holder: dict[str, NativeSequence] = {}

            def measure_seq(settings: Any) -> list[float]:
                if "timer" not in holder:
                    holder["timer"] = NativeSequence((native_source,), work_dir=work_dir)
                return sample_timer(holder["timer"], settings, restore, metadata=call.metadata)

            prev_close = call.close

            def close_seq() -> None:
                if "timer" in holder:
                    holder.pop("timer").close()
                if prev_close is not None:
                    prev_close()

            call.native_measure = measure_seq
            call.close = close_seq
            call.timing = "cpu_native_monotonic"
            return call

        class _HostTimer:
            supports_repeat = True

            def __init__(self, fn: Callable[[], Any]) -> None:
                self._fn = fn
                self._calibrated_repeat: int | None = None

            def run(self, repeat: int = 1) -> float:
                repeat = max(1, int(repeat))
                t0 = time.perf_counter()
                for _ in range(repeat):
                    self._fn()
                return (time.perf_counter() - t0) * 1000.0 / repeat

        host_timer = _HostTimer(call.launch)
        call.native_measure = lambda settings: sample_timer(
            host_timer, settings, restore, metadata=call.metadata
        )
        call.timing = "cpu_monotonic"
        return call

    def transfer_to_device(self, value: Any, device: str) -> Any:
        if hasattr(value, "to") and hasattr(value, "device"):
            return value.to("cpu")
        return value

    def transfer_to_host(self, value: Any, *, to_numpy: bool = False) -> Any:
        if to_numpy and hasattr(value, "detach"):
            return value.detach().cpu().numpy()
        return value

    def runtime_provenance(self, device: str) -> dict[str, dict[str, Any]]:
        cxx_words = shlex.split(os.environ.get("CXX", "c++"))
        info: dict[str, dict[str, Any]] = {
            "numpy": {"version": str(np.__version__), "path": str(Path(np.__file__).resolve())},
        }
        if cxx_words:
            info["host_cxx"] = command_version(cxx_words[0])
        torch_mod = sys.modules.get("torch")
        if torch_mod is not None and getattr(torch_mod, "__file__", None):
            info["torch"] = {
                "version": str(torch_mod.__version__),
                "path": str(Path(torch_mod.__file__).resolve()),
            }
        return info

    def time_microbenchmark(
        self,
        fn: Callable[[], Any],
        *,
        device: str = "cpu",
        warmup: int = 1,
        samples: int = 9,
    ) -> list[float]:
        for _ in range(warmup):
            fn()
        out = []
        for _ in range(samples):
            t0 = time.perf_counter_ns()
            fn()
            out.append(float(time.perf_counter_ns() - t0))
        return out


ADAPTER = CpuDeviceAdapter()
