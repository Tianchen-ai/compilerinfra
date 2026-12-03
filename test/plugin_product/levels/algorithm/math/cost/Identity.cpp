#include "compilerinfra/Assembly.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/IR/Verifier.h"

namespace CI_UNIT_NAMESPACE {
using namespace compilerinfra;
using namespace mlir;
void bind(Unit &u) {
  auto lower = [](OpPassManager &, const TargetProfile &) {
    return llvm::Error::success();
  };
  auto verify = [](ModuleOp m, const TargetProfile &) {
    return mlir::verify(m);
  };
  DialectGate gate;
  gate.allowedDialects = {"arith", "func"};
  gate.illegalDialects = {"func"};
  gate.illegalOps = {"arith.subi"};
  u.boundaries.push_back(
      {{"imported", lower, verify, gate}, COMPILERINFRA_SOURCE});
  u.boundaries.push_back({{"selected", lower, verify}, COMPILERINFRA_SOURCE});

  DecisionFamily f;
  f.name = "form";
  f.applies = [](Operation *op) { return isa<arith::ConstantOp>(op); };
  f.read = [](Operation *op) { return op->getAttr("sample.form"); };
  f.write = [](Operation *op, Attribute a) {
    op->setAttr("sample.form", a);
    return llvm::Error::success();
  };
  f.verify = [](Operation *, Attribute, const TargetProfile &) {
    return llvm::Error::success();
  };
  u.families.push_back(
      {{f, "math@imported", "math@selected"}, COMPILERINFRA_SOURCE});
  Strategy identity;
  identity.name = "identity";
  identity.family = u.qualify("form");
  identity.propose = [](Operation *op, const TargetProfile &,
                        AnalysisManager &) {
    return llvm::Expected<Attribute>(UnitAttr::get(op->getContext()));
  };
  u.strategies.push_back({std::move(identity), COMPILERINFRA_SOURCE});
  u.realizers.push_back(
      {{"consume", u.qualify("form"),
        [](Operation *op, Attribute, const TargetProfile &, RewriterBase &) {
          op->removeAttr("sample.form");
          return llvm::Error::success();
        }},
       COMPILERINFRA_SOURCE});
  u.costModels.push_back(
      {{"estimate", u.qualify("form"), "1",
        [](Operation *, const StructuralCandidate &,
           CostContext &c) -> llvm::Expected<CostEstimate> {
          if (!c.target.implementations.empty())
            return c.local(c.target.implementations.begin()->second.estimator);
          CostEstimate estimate;
          estimate.scope = "scalar";
          estimate.timeNs = 1;
          return estimate;
        }},
       COMPILERINFRA_SOURCE});
}
} // namespace CI_UNIT_NAMESPACE
