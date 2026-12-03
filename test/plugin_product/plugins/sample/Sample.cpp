#include "compilerinfra/Assembly.h"
#include "compilerinfra/Plugin.h"
#include "compilerinfra/Runtime.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Pass/Pass.h"
#include "mlir/Pass/PassManager.h"

namespace CI_UNIT_NAMESPACE {
using namespace compilerinfra;
using namespace mlir;
namespace {
struct DoubleConstants : PassWrapper<DoubleConstants, OperationPass<ModuleOp>> {
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(DoubleConstants)
  void runOnOperation() override {
    getOperation().walk([](arith::ConstantOp c) {
      if (!c.getType().isInteger(32))
        return;
      OpBuilder b(c);
      b.setInsertionPointAfter(c);
      auto sum = b.create<arith::AddIOp>(c.getLoc(), c, c);
      sum->setAttr("ci.implementation", b.getStringAttr("plugin/sample::add"));
    });
  }
};
} // namespace
PluginDescriptor describe() {
  PluginDescriptor d;
  d.name = "sample";
  d.owner = "exits/text";
  d.summary = "Emit a sum for each integer constant";
  if (ci_abi_version() != 1)
    d.summary = "plugin resolved a foreign product ABI";
  return d;
}
void bind(Unit &u) {
  u.contributions.push_back({{"double",
                              "text@ready",
                              [](OpPassManager &pm, const TargetProfile &) {
                                pm.addPass(std::make_unique<DoubleConstants>());
                                return llvm::Error::success();
                              },
                              {},
                              {}},
                             COMPILERINFRA_SOURCE});
  u.costModels.push_back(
      {{"add-cost", "levels/algorithm/math::form", "sample-v1",
        [](Operation *, const StructuralCandidate &,
           CostContext &) -> llvm::Expected<CostEstimate> {
          CostEstimate estimate;
          estimate.scope = "scalar";
          estimate.timeNs = 2;
          return estimate;
        }},
       COMPILERINFRA_SOURCE});
  ImplementationContract add;
  add.name = "add";
  add.operation = "arith.addi";
  add.symbol = "sample_add";
  add.operands = "i32, i32";
  add.layout = "scalar";
  add.accumulator = "i32";
  add.effects = "pure";
  add.numerical = "integer";
  add.estimator = u.qualify("add-cost");
  add.available = [](const TargetProfile &) { return llvm::Error::success(); };
  add.verify = [](Operation *op) { return success(isa<arith::AddIOp>(op)); };
  u.implementations.push_back({std::move(add), COMPILERINFRA_SOURCE});
}
} // namespace CI_UNIT_NAMESPACE
COMPILERINFRA_PLUGIN(CI_UNIT_NAMESPACE::describe, CI_UNIT_NAMESPACE::bind)
