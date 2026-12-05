"""Pluggable device timing, synchronization, and buffer-transfer adapters.

Adding a new device kind requires adding only `devices/<kind>.py` exporting `ADAPTER`.
"""

from __future__ import annotations

from contextlib import contextmanager
from functools import cache
import importlib
import os
from pathlib import Path
import pkgutil
import time
from typing import Any, Callable


_UNSET = object()


def map_leaves(value: Any, fn: Callable[[Any], Any]) -> Any:
    if isinstance(value, tuple):
        return tuple(map_leaves(item, fn) for item in value)
    if isinstance(value, list):
        return [map_leaves(item, fn) for item in value]
    if isinstance(value, dict):
        return {k: map_leaves(v, fn) for k, v in value.items()}
    return fn(value)


class DeviceAdapter:
    """Per-device-kind timing, synchronization, and transfer contract."""

    kind: str = ""
    exclusive_methods: tuple[str, ...] = ()
    default_operator_method: str | None = None

    @contextmanager
    def enter_window(self, device: str):
        yield

    def quiesce_before_timing(self, device: str) -> None:
        pass

    def begin_occupancy_probe(self, device: str) -> dict[str, Any] | None:
        return None

    def end_occupancy_probe(self, device: str, snapshot: dict[str, Any] | None) -> dict[str, Any]:
        return {"warn": False}

    def synchronize(self, call: Any) -> None:
        pass

    def handles_python_method(self, method: str) -> bool:
        return False

    def measure_call(self, call: Any, settings: Any, method: str) -> tuple[list[float], str]:
        raise NotImplementedError(f"{self.kind} does not implement Python timing method {method!r}")

    def describe_device(self, device: str) -> dict[str, Any]:
        return {}

    def timer_floor_us(self, device: str, method: str) -> float | None:
        if method == "host":
            return time.get_clock_info("perf_counter").resolution * 1e6
        if method == "cpu_native_monotonic":
            return time.clock_getres(time.CLOCK_MONOTONIC) * 1e6
        return None

    def runtime_provenance(self, device: str) -> dict[str, dict[str, Any]]:
        return {}

    def supports_prebound_dtype(self, dtype: str) -> bool:
        return True

    def attach_call(
        self,
        call: Any,
        *,
        native_source: Any = None,
        work_dir: Path | str | None = None,
        reset: Any = _UNSET,
    ) -> Any:
        return call

    def transfer_to_device(self, value: Any, device: str) -> Any:
        return value

    def transfer_to_host(self, value: Any, *, to_numpy: bool = False) -> Any:
        return value

    def time_microbenchmark(
        self,
        fn: Callable[[], Any],
        *,
        device: str,
        warmup: int = 1,
        samples: int = 9,
    ) -> list[float]:
        raise NotImplementedError(f"{self.kind} does not implement microbenchmark calibration timing")


@cache
def device_adapters() -> dict[str, DeviceAdapter]:
    found: dict[str, DeviceAdapter] = {}
    for mod_info in sorted(pkgutil.iter_modules(__path__), key=lambda m: m.name):
        if mod_info.name.startswith("_"):
            continue
        mod = importlib.import_module(f"{__name__}.{mod_info.name}")
        adapter = getattr(mod, "ADAPTER", None)
        if isinstance(adapter, DeviceAdapter) and adapter.kind:
            found[adapter.kind] = adapter
    return found


def device_kind_of(device: str) -> str:
    # Strip optional remote prefix 'host/cuda:0' -> 'cuda'
    local = device.rsplit("/", 1)[-1]
    return local.split(":", 1)[0]


def find_device_adapter(device_or_kind: str) -> DeviceAdapter | None:
    return device_adapters().get(device_kind_of(device_or_kind))


def get_device_adapter(device_or_kind: str) -> DeviceAdapter:
    adapter = find_device_adapter(device_or_kind)
    if adapter is None:
        raise NotImplementedError(f"no DeviceAdapter registered for {device_or_kind!r}")
    return adapter


def registered_timing_methods() -> frozenset[str]:
    methods = {"auto", "host", "native"}
    for adapter in device_adapters().values():
        methods.update(adapter.exclusive_methods)
    return frozenset(methods)


def adapter_for_method(method: str) -> DeviceAdapter | None:
    for adapter in device_adapters().values():
        if method in adapter.exclusive_methods:
            return adapter
    return None


def attach_device_call(
    call: Any,
    *,
    native_source: Any = None,
    work_dir: Path | str | None = None,
    reset: Any = _UNSET,
) -> Any:
    adapter = find_device_adapter(call.device)
    if adapter is None:
        return call
    return adapter.attach_call(call, native_source=native_source, work_dir=work_dir, reset=reset)


def transfer_to_device(value: Any, device: str) -> Any:
    adapter = find_device_adapter(device)
    if adapter is None:
        return value
    return map_leaves(value, lambda leaf: adapter.transfer_to_device(leaf, device))


def transfer_to_host(value: Any, device: str, *, to_numpy: bool = False) -> Any:
    adapter = find_device_adapter(device)
    if adapter is None:
        return value
    return map_leaves(value, lambda leaf: adapter.transfer_to_host(leaf, to_numpy=to_numpy))


def collect_device_provenance(device: str) -> dict[str, dict[str, Any]]:
    adapter = find_device_adapter(device)
    if adapter is None:
        return {}
    return adapter.runtime_provenance(device)
