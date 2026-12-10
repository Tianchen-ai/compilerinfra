# 登记和运行编译单元

## 独立编译原生插件

产品和扩展包中的 `plugins/<name>/CMakeLists.txt` 可以调用以下 helper。同一目录也可作为独立 CMake 工程，使用已安装的 SDK 和产品。

```cmake
cmake_minimum_required(VERSION 3.20)
project(cpu_inner_simd LANGUAGES C CXX)
if(NOT COMMAND compilerinfra_plugin)
  find_package(CompilerInfra 0.6.0 EXACT REQUIRED CONFIG)
endif()
compilerinfra_plugin(NAME cpu-inner-simd OWNER levels/execution/cpu SOURCES SIMD.cpp)
```

在 `SIMD.cpp` 中包含 `compilerinfra/Assembly.h`，实现返回 `PluginDescriptor` 的描述函数与 `void bind(Unit &)`。描述对象的 `name`、`owner` 可分别取 CMake 提供的 `CI_PLUGIN_NAME`、`CI_PLUGIN_OWNER`。在命名空间外用 `COMPILERINFRA_PLUGIN(CI_UNIT_NAMESPACE::describe, CI_UNIT_NAMESPACE::bind)` 导出入口。注册到该单元的组件可用 `plugin/cpu-inner-simd::<local-name>` 查询与切换。可运行示例见 [sample 插件](../test/plugin_product/plugins/sample/Sample.cpp)。

```sh
cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH="$SDK_PREFIX" \
  -DPRODUCT_PREFIX="$PRODUCT_PREFIX" -DPRODUCT_NAME=intentdsl \
  -DCMAKE_INSTALL_PREFIX="$PRODUCT_PREFIX"
cmake --build build --target install
```

插件链接宿主的产品共享库，应使用构建该产品时的 LLVM、C++ 标准库 ABI 和 SDK 头文件。打开产品时会自动发现 `lib/intentdsl.plugins/` 中的共享库。开发时也可用 `Compiler(lib, {"plugins": [path]})` 或 `compiler.derive({"plugins": [path]})` 显式加载。派生句柄继承父句柄的插件，`disabled_plugins` 替换禁用名单，传空数组可重新启用。已启用插件的名称与拥有单元可从 `describe()["plugins"]` 读取。引入新出口时，用描述对象的 `attachAt` 指定父节点边界，并在绑定函数中登记该出口的边界与 emitter。

## 检查边界与回放

`Boundary.gate` 可设置允许的方言、禁止的方言及禁止的完整 op 名称。边界先检查 gate，再调用产品 verifier。非空 gate 可在对应的 `describe()["components"][boundary]["dialect_gate"]` 查看。

编辑 `compile(..., through=..., text=True)` 输出的 MLIR 后，调用 `package, report = compiler.compile_replay(source, exit="mojo", after="cpu@formed")`。返回的 `CIMEAS1` 含完整发射产物，`compilerinfra.measured.unpack(package)` 可读取 header 与 payload。外部输入默认以输入内容的 SHA-256 标记来源，也可显式传入原始作者程序的 `root_sha256`。

开发宿主的 `ir-replay` 动作接受 `input`、`exit` 和 `after`。同时传入 `workload` 和 `output_dir` 时，产品的 Bench 适配器会收到本次回放生成的测量包。`verify-plugin` 接受插件名或 contribution ID、输入和出口，比较启停两次的边界 IR 与最终产物摘要。传入 `baseline` 可另外要求禁用时的 IR 与该句柄逐字节一致。

节点、出口或前端的登记文件包含 `compilerinfra/Assembly.h`，在 `CI_UNIT_NAMESPACE` 中实现 `void bind(compilerinfra::Unit &unit)`。框架生成对这些函数的强引用。使用 `COMPILERINFRA_SOURCE` 记录登记位置。查看已安装 driver 的 `--layout` 或宿主的 `layout`，可以定位实际登记点、边界次序和生效配置。

边界登记 verifier，也可登记构造 MLIR pipeline 的函数。Contribution 的 `after` 引用同一边界上的已登记贡献，`afterIfPresent` 允许指定缺席的贡献。启用的贡献按依赖顺序执行。

## 按 op 登记变换

在所属 `Unit::patterns` 中登记 `name`、完整边界名 `at`、`kind` 和填充函数 `populate`。`PatternKind::Rewrite` 向贪心重写器提供局部 pattern。`PatternKind::Conversion` 共享该边界的 `TypeConverter`，由 `DialectGate` 和贡献的 `dynamicOps` 描述转换目标。用类型、访问及目标能力匹配专门的实现，再为仍不合法的 op 注册通用降级。单个 op 无法走快路径时可以独立转换。

通过 `components` 的 `boundary` 和 `operation` 过滤器查找登记。框架用当前出口配置填充 pattern 集，从根 op、接口或 trait 推导匹配的 op。依赖目标能力的 pattern 集在相应能力配置后才会列出 op。可在对应 scope 的 `optimizations` 映射中切换单个集合。pattern 用 MLIR 的 `notifyMatchFailure` 给出拒绝原因，调用 `compile(..., explain=True)` 可在 Release 构建中查看匹配事件和原因。脚手架生成默认关闭的局部重写示例，转换写法参见样例插件。

DecisionFamily 定义在真实 IR 上读取、验证和写入决定的合同。FamilyBinding 指定作决定的边界和兑现决定的边界。Strategy 通过 propose 返回单个决定，通过 enumerate 返回有限的结构候选集。未匹配和提案错误有不同的返回值。Realizer 负责改写并消费已选属性。产品在默认配置的 nodes.<node>.decisions 中为每个家族选择完整的 strategies 列表与 realizer，名称使用 unit-path::local-name。一个出口可以在 exits.<exit>.decisions 中替换该条完整选择。可选变换在相应 scope 的 optimizations 映射中启停。目标选项属于 exits.<exit>.options。边界校验和必需变换保留在所有配置里。

`Compiler.compile` 接受文本或 bytecode 形式的根 IR。`through` 返回该边界的检查点；设置 `text=True` 可查看 MLIR 文本。将检查点和 `after` 交给同一条合法的出口路径，可以恢复编译。出口声明有序的 boundaries 并登记对应的合法化实现，最后一个出口边界仍位于 emitter 之前。扩展在已有出口的同形目录内登记变换或策略。子节点与出口服从同一条接出规则：接出点落在决定和物化之间时，接收单元必须提供私有 realizer，在自己的第一个边界之前兑现。单一私有实现自动选中；存在多个时，在接收单元的 decisions 中按家族指定 realizer。缺少实现的分支及其后代在 layout 中带有 valid=false 和原因。正常编译返回原生产物字节。

每个编译单元拥有一个可链接目标。生成规则可以在 compilerinfra_unit 中用 TABLEGEN 列出，每项采用 "ir/Input.td Output.inc -gen-..." 格式。SDK 调用 mlir_tablegen，并让单元依赖自己的 IncGen 目标。使用上游生成宏时也可用 DEPENDS 指定辅助目标。生成目录传播给链接该单元的消费者。公开头建议按 <product>/<unit>/<output>.inc 引用，使同一头文件可用于开发和安装。TABLEGEN 的输出自动安装；使用外部生成宏时用 PUBLIC_GENERATED_HEADERS 列出需要发布的 .inc。构建生成源码的登记位置使用 @generated/<unit>/ 前缀。LINK_LIBRARIES 接受 CMake 目标；外部库先声明为 imported target。
