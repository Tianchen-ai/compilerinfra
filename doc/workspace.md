# 工作区与运行约定

发布 compilerinfra、Intent 或 Intent-Bench 时，将本地 main 的候选 SHA 和所有受影响下游的 SHA 按依赖顺序推到临时 `staging`。确认这些 SHA 的全部工作流成功、四台硬件实际完成测试且依赖 SHA 一致后，才快进各仓 main、删除 staging 并同步镜像；上游只改 SDK 时也须触发两座下游仓库。

- **四仓与主线**：只维护四个平级公开仓（`compilerinfra`、`Intent`、`Intent-Bench`、`triton-weft`），公开 `main` 即唯一开发主线。所有仓库通过 `git config core.hooksPath .githooks` 启用 `.githooks/pre-push`，推送前自动执行 `gitleaks`（配置读取 `${XDG_CONFIG_HOME:-~/.config}/intentdsl/gitleaks.toml`）与私有词表扫描（`~/.config/intentdsl/privacy_scan.py`，缺私有词表时自动跳过）；私有词表、凭据与机器地址只放在 `~/.config` 或 vault，绝不入库。
- **树外构建**：CMake 构建一律放在树外目录（如 `build/<preset>` 或工作区外部构建目录），产品通过已安装的 CMake SDK 和 Python 包消费框架。
- **XDG 缓存**：编译产物与调优结果分目录缓存在 `${XDG_CACHE_HOME:-~/.cache}/intentdsl`（或 `INTENT_CACHE_DIR`），默认上限 4 GiB LRU 淘汰（`INTENT_CACHE_MAX_SIZE`），缓存键包含 IR、数值许可、工具链、目标架构与静态构建标识；开发调试需强制重编时设 `INTENT_ALWAYS_COMPILE=1` 跳过缓存读取并在原缓存目录覆写对应键（不要靠更换缓存目录触发重编）。Bench 编译缓存默认上限 8 GiB（`INTENT_BENCH_CACHE_MAX_SIZE`），原生参照共享库缓存在 `${XDG_CACHE_HOME:-~/.cache}/intent-bench/native`。
- **就地执行与 `runs/<id>`**：在目标机上就地安装、编译、执行和测量，不做跨机临时产物分发。`Intent-Bench` 默认输出根目录为 `${XDG_STATE_HOME:-~/.local/state}/intent-bench`（可通过 `INTENT_BENCH_OUTPUT_ROOT` 覆盖），每次运行写入独立的 `runs/<id>/` 目录，并通过原子替换更新 `latest` 软链接指向最新一次运行，默认保留最近 50 次历史运行（`INTENT_BENCH_MAX_RUNS`，绝不删除 `latest` 或持锁运行）；正式里程碑计分板 CSV 存于 `results/<ver>/`。
- **设备互斥锁**：目标机计时锁按规范化设备身份命名为 `/tmp/compilerinfra-<device>.lock`（CPU 统一为 `cpu`，CUDA/MLU 解析物理卡号如 `cuda-0`、`mlu-0`），由 `compilerinfra-bench` 设备层自动获取并支持外层 `flock` 重入。
- **Worktree 与临时目录**：并行开发使用独立 git worktree，合入 `main` 后用 `compilerinfra-dev workspace gc [root]` 清理干净且分支已合入的 worktree（含未提交改动的 worktree 自动保留）。正式设计文档放在 `doc/`；agent 的临时草稿与本地自检放在被忽略的 `.work/`。
