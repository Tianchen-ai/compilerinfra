#include "BoundaryPatterns.h"
#include "mlir/Config/mlir-config.h"
#include "mlir/IR/BuiltinDialect.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/Pass/Pass.h"
#include "mlir/Transforms/DialectConversion.h"
#include "mlir/Transforms/GreedyPatternRewriteDriver.h"
#include "llvm/ADT/ScopeExit.h"

using namespace compilerinfra;
using namespace compilerinfra::detail;
using namespace mlir;

namespace {
bool isConversion(const PatternContribution &set) {
  return set.kind == PatternKind::Conversion;
}

std::string gateMessage(llvm::StringRef at) {
  return ("forbidden at boundary '" + at + "' by dialect gate").str();
}

ConversionTarget targetFor(MLIRContext &ctx, const BoundaryPatterns &stage) {
  const auto &gate = stage.gate;
  ConversionTarget target(ctx);
  target.markUnknownOpDynamicallyLegal([&gate](Operation *op) {
    return gate.allowedDialects.empty() ||
           gate.allowedDialects.count(op->getName().getDialectNamespace().str());
  });
  for (const auto &dialect : gate.illegalDialects)
    target.addIllegalDialect(dialect);
  target.addLegalOp<ModuleOp>();
  for (const auto &op : gate.illegalOps)
    target.addIllegalOp(OperationName(op, &ctx));
  std::map<std::string, std::vector<OpLegality>> rules;
  for (const auto &[op, check] : gate.dynamicOps)
    rules[op].push_back(check);
  for (const auto &set : stage.enabled)
    for (const auto &[op, check] : set.dynamicOps)
      rules[op].push_back(check);
  for (auto &[op, checks] : rules)
    target.addDynamicallyLegalOp(
        OperationName(op, &ctx),
        [checks = std::move(checks), profile = stage.profile.get()](Operation *op) {
          return llvm::all_of(checks,
                              [&](const auto &check) { return check(op, *profile); });
        });
  return target;
}

class ExplainPatterns : public RewriterBase::Listener {
public:
  ExplainPatterns(llvm::StringRef at, const PatternObserver &emit)
      : at(at), emit(emit) {}

  void notifyPatternBegin(const Pattern &pattern, Operation *op) override {
    name = pattern.getDebugName();
    operation = op->getName().getStringRef();
    location = op->getLoc();
    reason.clear();
  }

  void notifyPatternEnd(const Pattern &, LogicalResult status) override {
    if (failed(status) && reason.empty())
      publish(location, "pattern_rejected", {});
    name = {};
    operation = {};
    location = {};
    reason.clear();
  }

  void notifyMatchFailure(Location loc,
                          function_ref<void(Diagnostic &)> callback) override {
    Diagnostic diagnostic(loc, DiagnosticSeverity::Remark);
    callback(diagnostic);
    reason = diagnostic.str();
    publish(loc, "pattern_match_failure", reason);
  }

private:
  void publish(LocationAttr loc, llvm::StringRef action,
               llvm::StringRef reason) const {
    std::string printed;
    if (loc)
      llvm::raw_string_ostream(printed) << loc;
    emit(llvm::json::Object{{"action", action},
                           {"boundary", at.str()},
                           {"pattern", name.str()},
                           {"operation", operation.str()},
                           {"location", std::move(printed)},
                           {"reason", reason.str()}});
  }

  llvm::StringRef at, name, operation;
  const PatternObserver &emit;
  LocationAttr location;
  std::string reason;
};

// MLIR 20 installs its rollback listener on the rewriter and only delivers
// match-failure reasons to ConversionConfig::notifyCallback under LLVM_DEBUG.
// Keep its listener in the chain for IR changes and receive the reason here.
class ExplainConversionPattern final : public RewritePattern {
public:
  ExplainConversionPattern(std::unique_ptr<RewritePattern> pattern,
                           ExplainPatterns &explain)
      : RewritePattern(*pattern), pattern(std::move(pattern)), explain(explain) {}

  LogicalResult matchAndRewrite(Operation *op,
                                PatternRewriter &rewriter) const override {
    struct Listener : RewriterBase::ForwardingListener {
      Listener(OpBuilder::Listener *original, ExplainPatterns &explain)
          : ForwardingListener(original), explain(explain) {}

      void notifyMatchFailure(
          Location loc, function_ref<void(Diagnostic &)> callback) override {
        explain.notifyMatchFailure(loc, callback);
      }

      ExplainPatterns &explain;
    };
    auto *original = rewriter.getListener();
    Listener listener(original, explain);
    rewriter.setListener(&listener);
    auto restore = llvm::make_scope_exit([&] { rewriter.setListener(original); });
    return pattern->matchAndRewrite(op, rewriter);
  }

private:
  std::unique_ptr<RewritePattern> pattern;
  ExplainPatterns &explain;
};

class ApplyBoundaryPatterns
    : public PassWrapper<ApplyBoundaryPatterns, OperationPass<ModuleOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(ApplyBoundaryPatterns)
  ApplyBoundaryPatterns(BoundaryPatterns stage, PatternObserver observe)
      : stage(std::move(stage)), observe(std::move(observe)) {}

  void getDependentDialects(DialectRegistry &registry) const override {
    if (stage.dependentDialects)
      stage.dependentDialects(registry);
    for (const auto &set : stage.enabled)
      if (set.dependentDialects)
        set.dependentDialects(registry);
  }

  void runOnOperation() override {
    if (observe)
      for (const auto &set : stage.enabled)
        if (set.dependentDialects)
          observe(llvm::json::Object{
              {"action", "pattern_dependencies"},
              {"boundary", stage.at},
              {"implementation", set.name},
              {"dependent_dialects", declaredDialectNames(set.dependentDialects)}});
    ModuleOp module = getOperation();
    ExplainPatterns listener(stage.at, observe);
    if (llvm::any_of(stage.enabled, [](const auto &set) { return !isConversion(set); })) {
      RewritePatternSet patterns(&getContext());
      populate(patterns, nullptr);
      GreedyRewriteConfig config;
      config.listener = observe ? &listener : nullptr;
      config.fold = false;
      config.cseConstants = false;
      config.enableRegionSimplification = GreedySimplifyRegionLevel::Disabled;
      if (failed(applyPatternsGreedily(module, std::move(patterns), config))) {
        module.emitError("local patterns did not converge at boundary '")
            << stage.at << "'";
        return signalPassFailure();
      }
    }
    if (!stage.converts())
      return;
    // A validation-only gate must reject illegal input even if MLIR could fold
    // an illegal op away. Conversion sets explicitly opt into legalization.
    if (!llvm::any_of(stage.enabled, isConversion) && failed(stage.verify(module)))
      return signalPassFailure();
    auto target = targetFor(getContext(), stage);
    TypeConverter converter;
    converter.addConversion([](Type type) { return type; });
    RewritePatternSet patterns(&getContext());
    populate(patterns, &converter);
    ConversionConfig config;
    if (observe) {
      config.listener = &listener;
      for (auto &pattern : patterns.getNativePatterns())
        pattern =
            std::make_unique<ExplainConversionPattern>(std::move(pattern), listener);
    }
    ScopedDiagnosticHandler diagnostics(&getContext(), [&](Diagnostic &d) {
      if (d.getSeverity() == DiagnosticSeverity::Error &&
          llvm::StringRef(d.str()).starts_with("failed to legalize operation"))
        d.attachNote() << gateMessage(stage.at);
      return failure();
    });
    if (failed(applyFullConversion(module, target, std::move(patterns), config)))
      signalPassFailure();
  }

private:
  void populate(RewritePatternSet &patterns, TypeConverter *converter) {
    for (const auto &set : stage.enabled)
      if (isConversion(set) == bool(converter))
        set.populate(patterns, converter, *stage.profile);
  }

  BoundaryPatterns stage;
  PatternObserver observe;
};
} // namespace

std::set<std::string>
compilerinfra::detail::patternOperations(RewritePatternSet &patterns) {
  std::set<std::string> operations;
  for (const auto &pattern : patterns.getNativePatterns()) {
    if (auto root = pattern->getRootKind()) {
      operations.insert(root->getStringRef().str());
      continue;
    }
    auto interface = pattern->getRootInterfaceID();
    auto trait = pattern->getRootTraitID();
    if (!interface && !trait) {
      operations.insert("*");
      continue;
    }
    for (auto op : patterns.getContext()->getRegisteredOperations())
      if (interface ? op.hasInterface(*interface) : op.hasTrait(*trait))
        operations.insert(op.getStringRef().str());
  }
#if MLIR_ENABLE_PDL_IN_PATTERNMATCH
  // PDL has no native root metadata. Keep the provider visible in op queries.
  if (patterns.getPDLPatterns().getModule())
    operations.insert("*");
#endif
  return operations;
}

llvm::json::Array
compilerinfra::detail::declaredDialectNames(const RegisterDialects &declare) {
  DialectRegistry registry;
  if (declare)
    declare(registry);
  llvm::json::Array names;
  for (auto name : registry.getDialectNames())
    if (name != BuiltinDialect::getDialectNamespace())
      names.emplace_back(name.str());
  return names;
}

bool BoundaryPatterns::converts() const {
  return !gate.allowedDialects.empty() || !gate.illegalDialects.empty() ||
         !gate.illegalOps.empty() || !gate.dynamicOps.empty() ||
         llvm::any_of(enabled, isConversion);
}

void BoundaryPatterns::build(OpPassManager &pm,
                             const PatternObserver &observe) const {
  pm.addPass(std::make_unique<ApplyBoundaryPatterns>(*this, observe));
}

LogicalResult BoundaryPatterns::verify(ModuleOp module) const {
  if (!converts())
    return success();
  auto target = targetFor(*module.getContext(), *this);
  return success(!module.walk<WalkOrder::PreOrder>([&](Operation *op) {
    if (target.isLegal(op))
      return WalkResult::advance();
    op->emitOpError(gateMessage(at));
    return WalkResult::interrupt();
  }).wasInterrupted());
}
