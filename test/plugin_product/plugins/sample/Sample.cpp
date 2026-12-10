#include "compilerinfra/Assembly.h"
#include "compilerinfra/Plugin.h"
#include "compilerinfra/Runtime.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Transforms/DialectConversion.h"

namespace CI_UNIT_NAMESPACE {
using namespace compilerinfra;
using namespace mlir;
namespace {
constexpr llvm::StringLiteral expanded = "sample.expanded";

struct RejectConstant : OpConversionPattern<arith::ConstantOp> {
  RejectConstant(TypeConverter &converter, MLIRContext *context)
      : OpConversionPattern(converter, context, 2) {}

  LogicalResult matchAndRewrite(arith::ConstantOp c, OpAdaptor,
                                ConversionPatternRewriter &rewriter) const override {
    return rewriter.notifyMatchFailure(c, "sample conversion declined");
  }
};

struct DoubleConstant : OpConversionPattern<arith::ConstantOp> {
  using OpConversionPattern::OpConversionPattern;
  LogicalResult matchAndRewrite(arith::ConstantOp c, OpAdaptor,
                                ConversionPatternRewriter &rewriter) const override {
    rewriter.modifyOpInPlace(c, [&] {
      c->setAttr(expanded, rewriter.getUnitAttr());
    });
    rewriter.setInsertionPointAfter(c);
    auto sum = rewriter.create<arith::AddIOp>(c.getLoc(), c, c);
    sum->setAttr("ci.implementation",
                 rewriter.getStringAttr("plugin/sample::add"));
    return success();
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
  PatternContribution doubling{
      "double", "text@ready", PatternKind::Conversion,
      [](RewritePatternSet &patterns, TypeConverter *converter,
         const TargetProfile &) {
        patterns.add<RejectConstant, DoubleConstant>(*converter,
                                                      patterns.getContext());
      }};
  doubling.dynamicOps[arith::ConstantOp::getOperationName().str()] =
      [](Operation *op, const TargetProfile &) {
        return !cast<arith::ConstantOp>(op).getType().isInteger(32) ||
               op->hasAttr(expanded);
      };
  u.patterns.push_back({std::move(doubling), COMPILERINFRA_SOURCE});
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
