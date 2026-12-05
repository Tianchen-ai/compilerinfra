# Changelog

## Unreleased

- Remove cross-process device locks from the timing layer; contention is reported from occupancy and dispersion signals, as in `torch.utils.benchmark`.

## 0.6.0

### Architecture & Component Tree
- Establish public `main` as the single development line across CompilerInfra products, with product compilation units declared in `product.json` and linked into a self-describing shared library (`ci_*` C ABI v1).
- Propagate `-fno-rtti` automatically from `CompilerInfra::Core` and `CompilerInfra::Runtime` when `LLVM_ENABLE_RTTI=OFF`, enabling out-of-the-box builds against both upstream static LLVM/MLIR archives and distribution shared packages.
- Auto-discover installed `lib<product>.so` libraries in `compilerinfra-dev` (`layout`, `components`, `doctor`, `bench-describe`) and add `compilerinfra-dev workspace gc` for cleaning merged Git worktrees.

### Direct `pip install` Packaging
- Publish standalone pure-Python `py3-none-any` distributions on PyPI: `compilerinfra`, `compilerinfra-bench`, and `compilerinfra-agent`.
- Use clean semantic release versions (`0.6.0`) for release builds and Triton-style `+git<sha>` local versions (`0.6.0+git<sha8>`) for source checkouts.

### In-Place Target Execution & Bench Skeleton (`compilerinfra-bench`)
- Consolidate the domain-independent benchmark skeleton around four single-file extension points: product exits (`ExitSpec`), workloads (`SuiteRegistry`), device synchronization timers (`cuda`, `mlu`, `cpu` with interleaved IQR dispersion and contention warnings), and `ReferenceProvider` baselines.
- Unify per-device file locks under `/tmp/compilerinfra-<device>.lock` acquired automatically inside the device timing layer.

### Numerical Verdict Primitives
- Provide dual-oracle FP64 numerical verification (`evaluate_outputs`, `run_dual_oracle`): enforce exact integer/index equality, NaN/Inf position and sign matching, and out-of-bounds sentinel guards, followed by dtype tolerances and PyTorch Dynamo `same()` relative error bounds against FP64.
- Select each row's primary scoreboard baseline as the fastest mature implementation on the same device (`select_strongest_reference`).
