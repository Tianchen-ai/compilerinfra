"""CompilerInfra domain-independent benchmark harness and numerical verdict package."""

from .devices import (
    DeviceAdapter,
    attach_device_call,
    collect_device_provenance,
    find_device_adapter,
    get_device_adapter,
    map_leaves,
    registered_timing_methods,
    transfer_to_device,
    transfer_to_host,
)
from .devices.cpu import NativeSequence, sample_native_call, sample_timer
from .devices.cuda import cuda_event_batch
from .devices.mlu import cnrt_timer
from .exits import ExitSpec, discover_product_exits, parse_exits_mapping, resolve_device_for_kind
from .numerics import (
    IndexLookupSpec,
    ProbeSpec,
    SentinelGuard,
    ToleranceOverride,
    assert_verdict,
    evaluate_outputs,
    fp64_execution,
    promote_fp64,
    run_dual_oracle,
    seed_sentinel,
    summarize_size_scaling,
)
from .provenance import (
    collect_provenance,
    command_version,
    distribution_provenance,
    git_checkout_provenance,
)
from .providers import (
    ProviderClaim,
    ProviderRegistry,
    ReferenceProvider,
    SemanticTier,
    discover_providers,
)
from .registry import SuiteRegistry, WorkloadDeclaration
from .scoreboard import (
    CandidateMeasurement,
    StrongestReferenceSelection,
    select_strongest_reference,
)
from .timing import (
    ContentionReport,
    IQR_GROSS_REL_THRESHOLD,
    IQR_WARN_REL_THRESHOLD,
    LatencyComparison,
    ROUND_DRIFT_REL_THRESHOLD,
    compare_latency,
    device_window,
    evaluate_contention,
    evaluate_round_dispersion,
    execute_timed_stages,
    fit_linear_transfer,
    measure_call,
    reset_call,
    synchronize_call,
    write_calibration_profile,
)

try:
    from importlib.metadata import version as _pkg_version

    __version__ = _pkg_version("compilerinfra-bench")
except Exception:
    __version__ = "0.6.0"

__all__ = [
    "CandidateMeasurement",
    "ContentionReport",
    "DeviceAdapter",
    "ExitSpec",
    "IQR_GROSS_REL_THRESHOLD",
    "IQR_WARN_REL_THRESHOLD",
    "IndexLookupSpec",
    "LatencyComparison",
    "NativeSequence",
    "ProbeSpec",
    "ProviderClaim",
    "ProviderRegistry",
    "ROUND_DRIFT_REL_THRESHOLD",
    "ReferenceProvider",
    "SemanticTier",
    "SentinelGuard",
    "StrongestReferenceSelection",
    "SuiteRegistry",
    "ToleranceOverride",
    "WorkloadDeclaration",
    "assert_verdict",
    "attach_device_call",
    "cnrt_timer",
    "collect_device_provenance",
    "collect_provenance",
    "command_version",
    "compare_latency",
    "cuda_event_batch",
    "device_window",
    "discover_product_exits",
    "discover_providers",
    "distribution_provenance",
    "evaluate_contention",
    "evaluate_outputs",
    "evaluate_round_dispersion",
    "execute_timed_stages",
    "find_device_adapter",
    "fit_linear_transfer",
    "fp64_execution",
    "get_device_adapter",
    "git_checkout_provenance",
    "map_leaves",
    "measure_call",
    "parse_exits_mapping",
    "promote_fp64",
    "registered_timing_methods",
    "reset_call",
    "resolve_device_for_kind",
    "run_dual_oracle",
    "sample_native_call",
    "sample_timer",
    "seed_sentinel",
    "select_strongest_reference",
    "summarize_size_scaling",
    "synchronize_call",
    "transfer_to_device",
    "transfer_to_host",
    "write_calibration_profile",
]
