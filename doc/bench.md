# 独立评测骨架（`compilerinfra-bench`）

核心仓提供领域无关的独立评测底座 `bench/`（安装包 `compilerinfra-bench`），具体评测集保留在产品各自的独立 Bench 仓（如 `Intent-Bench`、`triton-weft-bench`）。

## 1. 仓库边界

| 归属 | 承载内容 |
|---|---|
| `compilerinfra`（`cmake/`、`python/compilerinfra/`） | `CIMEAS1` 自描述产物包与 `compile_runtime` 回执（含构建 `fingerprint`、SDK/产品版本及已解析 IR 生效数值许可头 `numerical_permissions`）、结构代价模型预测误差计分。保持零第三方依赖。 |
| `compilerinfra/bench/`（`compilerinfra-bench`） | 通用评测机制：`PreparedCall` 与结果/计分板 schema（含默认档与同语义最强成熟参照选择）、轻量工具链与包版本记录（`collect_provenance`）、设备占用与样本离散度干扰告警（`evaluate_contention` / `evaluate_round_dispersion`）、设备计时插件与校准微基准计时器、冷热阶段拆分与 IQR 倍率区间判定、数值正确性判据（双参照、硬检查与哨兵、RMS 缩放 `assert_close`、Dynamo `same()` k 倍规则、探针、带理由覆盖、按索引回查原值原语）、`SuiteRegistry` 与 `ReferenceProvider` 协议。零依赖任何产品包；`torch` 等设备框架按需延迟导入。 |
| 产品 Bench 套件（如 `Intent-Bench`） | 具体 workload 与输入构造、数学 oracle、成熟库绑定（ATen/GGML/CNNL/CUB 等）与不透明 `ReferenceProvider` tag 词表、算子输出规范化（如 MoE 并列块排序）、带出处理由的 `ToleranceOverride`、产品的公开 JIT/产物绑定器。 |
| 产品出口（`exits/<exit>/`） | 校准微核源码及 `capabilities/<profile>.calibration.json` 机器参数；微核由骨架的校准计时 harness 驱动。 |

dtype 精度特性（含 FP32/FP16/BF16/FP64 及 E4M3FN/E5M2 等低精度浮点格式表）属于通用数值知识，归骨架维护；按算子名分支的特判禁止进入骨架。

## 2. 登记与 MCP 查询

- 套件通过纯声明式 `SuiteRegistry` 登记 workload 元数据、源码位置（`file:line`）、参测标签与容差覆盖，登记期禁止导入设备 SDK 或触发编译。
- `compilerinfra-dev` 读取产品 `product.json` 的 `bench` 字段（自动解析已安装的 `lib<product>.so`），提供只读 `bench-list` 与 `bench-describe`，并与产品已安装的 `layout["exits"]` 及设备类别联表，返回 workload 登记位置（`file:line`）、可达出口、适用设备、同设备参照及就地复现命令（`reproduce`）：
  ```sh
  compilerinfra-dev --workspace <product_dir> bench-list '{"exit": "triton"}'
  compilerinfra-dev --workspace <product_dir> bench-describe <workload_id>
  ```

## 3. 单点生长规则

禁止新增 `group8` 等按批次、里程碑或版本代际命名的文件；套件与产品示例目录一律按稳定领域划分。四类扩展各自只改一处：

1. **新增出口**：只在产品仓 `exits/<exit>/` 登记并声明 `device_kind`，在对应 `runtime/<exit>/binding/target.py` 的 `toolchain_provenance()` 声明其下游编译器版本读取；套件经产品公开接口动态枚举出口，不维护静态出口元组。
2. **新增设备**：只在骨架 `compilerinfra/bench/compilerinfra_bench/devices/<kind>.py` 登记一处 `DeviceAdapter`（互斥锁键、缓存冲刷、流同步、硬件计时器、`runtime_provenance`），由包自动发现。
3. **新增参照实现**：只在套件 `providers/<lib>.py` 登记一处 `ReferenceProvider`（自动发现，声明 `category` 为 `compiled`、`library` 或 `eager`）；匹配所用的 tag 对骨架保持为不透明字符串，词表归套件（可同时包含算子专属 tag 与通用能力 tag，如绑定纯 PyTorch `oracle` 的 `pytorch:oracle`、`inductor:oracle`）。计分板由骨架 `select_strongest_reference` 按同设备已声明且通过数值判据的候选自动选最快实现为主对照，`eager` 保留为辅助列，`compiled`（如 Inductor）编译或数值失败显式记录原因并回退次强参照。
4. **新增 workload**：作者程序写在产品仓 `examples/<domain>/` 下；Bench 侧只在套件对应领域模块 `workloads/<domain>.py` 登记一处规格（含输入、数学 oracle、参测能力 tag 与必要的带理由覆盖）。

## 4. 独立性与演进纪律

- **公开契约边界**：`compilerinfra-bench` 与产品套件均不得导入产品私有编译模块（如 `levels.*`、`exits.*`）；套件只调用产品公开入口（如 `intentdsl.jit`）或经 `compilerinfra.measured.unpack` 读取 `CIMEAS1` 产物字节及包头中的生效数值许可。该约束并入既有检查，不另建测试矩阵。
- **无旁路迁移**：每次向骨架迁移一个机制，必须在同一步内完成“实现骨架机制、切换真实调用者、删除旧实现”。不预建无真实调用者的空模块，不保留兼容重导出层或旧名别名。对外仅保持 CLI、环境配置、workload/case 标识与结果 schema 稳定。
- **安装路径**：`compilerinfra-bench` 随公开仓 `Tianchen-ai/compilerinfra` 的 `bench/` 子目录发布，与 `compilerinfra` SDK 同版本演进；在源码环境中执行 `python -m pip install ./compilerinfra/bench`（独立安装亦可直接指定公开 Git 仓库 `#subdirectory=bench`），无需非公开资产。
- **随内容演进的版本号**：公开安装路径上的包（`compilerinfra`、`compilerinfra-agent`、`compilerinfra-bench`、产品 Python 包与原生库、`weft-core`/`triton` 及产品套件）统一采用 PEP 440 单调本地版本号 `<release>+<commit_count>.g<sha8>[.d<hash8>]`（sdist 回退读取 `PKG-INFO` 或内容摘要）。选择该方案的理由有三：一是前置整数提交计数使版本号沿提交单调递增（裸 `+g<sha>` 按字典序比较会在高位十六进制回退时阻止 `pip install -U` 升级），工作树未提交改动追加 `.d<hash8>` 同样触发升级；二是 PEP 440 本地段在无本地段的 `==<release>` 依赖匹配中被忽略，无需每次提交跨仓同步锁版本；三是纯标准库构建期计算，不引入 `setuptools-scm` 等外部构建依赖，离线 `--no-build-isolation` 环境可直接构建，同时预编译 wheel 自带 `<sha8>` 供 `evaluate_provenance` 核验来源。
- **日常验证**：每步迁移以既有套件流程验证（数值结论一致、计时处于噪声带内），并在全新虚拟环境中按公开 README 完整安装复跑。当编译输出与某个参照结果不同时，按公开入口的三步流程核对（先查 `inspect` 中生效许可，再跑 Bench 数值判据，判据内属合法差异、判据外列为 bug 候选），以 [Intent 工具书](https://github.com/Tianchen-ai/Intent/blob/main/doc/manual.zh.md#结果和参照不同时怎么判断) 与产品套件数值文档为准。
- **计时干扰告警**：
  - 计时不对设备加跨进程锁，和 `torch.utils.benchmark`、Triton `do_bench` 一样，由下面的占用与离散度信号报告干扰；同进程同时映射双 OpenMP 运行时（`libgomp` 与 `libiomp5`/`libomp`）时，CPU 适配器在进入计时窗口前按 `KMP_BLOCKTIME` 静默等待上一实现工作线程停泊，消除跨运行时自旋抢核。
  - 每次测量的 `execute_timed_stages` 同时采样两路信号：（1）设备外部占用（CPU 比较计时亲和核在 `/proc/stat` 的忙 tick 增量与当前进程树 `/proc/<pid_tree>/stat` 的 `utime+stime+cutime+cstime` 增量；CUDA 通过 `nvidia-smi pmon` 过滤纯计算 `'C'` 进程并检测同卡其他计算上下文 PID 的活动，因消费级 GeForce 驱动对单进程 SM% 返回 `'-'` 且整卡利用率为含当前进程自身的约 1s 滑动平均；MLU 通过 `cnmon` 检测同卡其他上下文 PID 的活动，因 `cnmon` 不提供单进程 IPU% 且整卡利用率同样为滑动平均，同时 `enter_window` 将 `torch_mlu` 静默 CPU 回退与 BF16 跳过编译警告转为显式错误）；（2）样本离散度（参照 PyTorch `torch.utils.benchmark.utils.common.Measurement` 的 `_IQR_WARN_THRESHOLD = 0.10` 与 `_IQR_GROSS_WARN_THRESHOLD = 0.25` 及 `pyperf` 的 `10%` 变异告警，单轮 `IQR/median >= 25%` 且 `IQR >= 20 us` 计为受环境干扰；多轮重复测量的中位数漂移 `(max - min) / min >= 25%` 且 `>= 50 us` 同样计为受干扰）。任一信号触发即在元数据记录告警并在 CLI 输出显式提示，保留实际测量结果。
