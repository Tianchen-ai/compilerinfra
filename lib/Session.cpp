#include "compilerinfra/Session.h"
#include "DecisionProgram.h"
#include "mlir/Bytecode/BytecodeWriter.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Interfaces/FunctionInterfaces.h"
#include "mlir/Pass/Pass.h"
#include "llvm/Support/raw_ostream.h"
#include <set>
#include <tuple>

using namespace compilerinfra;
using llvm::createStringError;
using mlir::ModuleOp;

namespace {
class ObserveIR
    : public mlir::PassWrapper<ObserveIR, mlir::OperationPass<ModuleOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(ObserveIR)
  explicit ObserveIR(std::function<void(ModuleOp)> record)
      : record(std::move(record)) {}
  void runOnOperation() override {
    record(getOperation());
    markAllAnalysesPreserved();
  }

private:
  std::function<void(ModuleOp)> record;
};

struct ExecutableStage {
  const Stage &spec;
  std::unique_ptr<mlir::PassManager> passes;
};

// Preserve errors and attached notes for library callers. Warnings and remarks
// continue to the product's diagnostic handlers.
class Diagnostics {
public:
  Diagnostics(mlir::MLIRContext &context, bool forward)
      : handler(&context, [this, forward](mlir::Diagnostic &diagnostic) {
          if (diagnostic.getSeverity() != mlir::DiagnosticSeverity::Error)
            return mlir::failure();
          llvm::raw_string_ostream out(messages);
          out << diagnostic.getLocation() << ": " << diagnostic << '\n';
          for (const auto &note : diagnostic.getNotes())
            out << note.getLocation() << ": note: " << note << '\n';
          return mlir::success(!forward);
        }) {}

  llvm::Error finish(llvm::Error error) {
    if (messages.empty())
      return error;
    return llvm::joinErrors(std::move(error), createStringError(messages));
  }

private:
  std::string messages;
  mlir::ScopedDiagnosticHandler handler;
};

struct Bounds {
  size_t begin, end; // half-open stage interval
};

bool isStrictSemanticValue(llvm::StringRef value) {
  return value.empty() || value == "ieee" || value == "ieee,ieee" ||
         value == "none" || value == "source" || value == "rn" ||
         value == "off" || value == "highest" || value == "strict" ||
         value == "unspecified" || value == "undocumented";
}

struct NumericalPermissionCollector {
  struct BindingKey {
    std::string reference, attribute, value, source;
    bool operator<(const BindingKey &o) const {
      return std::tie(reference, attribute, value, source) <
             std::tie(o.reference, o.attribute, o.value, o.source);
    }
  };
  struct BindingInfo {
    std::string boundary;
    std::set<std::string> operations;
    bool hasNonFunctionOp = false;
  };
  struct OpPermInfo {
    std::string boundary;
    std::set<std::string> operations;
  };

  std::optional<llvm::DenormalMode> funcDenormal;
  std::map<BindingKey, BindingInfo> bindings;
  std::map<std::string, OpPermInfo> opFastMath;
  std::map<std::string, OpPermInfo> approxFastMath;
  std::map<std::string, OpPermInfo> opDenormal;

  void observe(llvm::StringRef boundary, ModuleOp module) {
    using FMF = mlir::arith::FastMathFlags;
    constexpr FMF approxMask =
        FMF::afn | FMF::arcp | FMF::nsz | FMF::nnan | FMF::ninf;
    module.walk([&](mlir::Operation *op) {
      if (op == module.getOperation())
        return;
      bool isFn = llvm::isa<mlir::FunctionOpInterface>(op);
      std::string opName = op->getName().getStringRef().str();
      for (llvm::StringRef attrName :
           {"denormal-fp-math", "ci.denormal_mode"}) {
        if (auto s = op->getAttrOfType<mlir::StringAttr>(attrName)) {
          auto parsed = llvm::parseDenormalFPAttribute(s.getValue());
          if (!parsed.isValid())
            continue;
          if (isFn) {
            if (!funcDenormal || parsed != llvm::DenormalMode::getIEEE())
              funcDenormal = parsed;
          } else if (parsed != llvm::DenormalMode::getIEEE()) {
            auto &entry = opDenormal[parsed.str()];
            if (entry.boundary.empty())
              entry.boundary = boundary.str();
            entry.operations.insert(opName);
          }
        }
      }
      if (auto dict = op->getAttrOfType<mlir::DictionaryAttr>("ci.semantics")) {
        for (const auto &named : dict) {
          auto spec = llvm::dyn_cast<mlir::DictionaryAttr>(named.getValue());
          if (!spec)
            continue;
          auto ref = spec.getAs<mlir::StringAttr>("reference");
          auto val = spec.getAs<mlir::StringAttr>("value");
          auto src = spec.getAs<mlir::StringAttr>("source");
          if (!ref || !val)
            continue;
          BindingKey key{ref.getValue().str(), named.getName().str(),
                         val.getValue().str(),
                         src ? src.getValue().str() : std::string{}};
          auto &info = bindings[key];
          if (info.boundary.empty())
            info.boundary = boundary.str();
          info.operations.insert(opName);
          if (!isFn)
            info.hasNonFunctionOp = true;
        }
      }
      FMF flags = effectiveFastMath(op, FMF::none);
      if (flags != FMF::none) {
        std::string spelled = mlir::arith::stringifyFastMathFlags(flags);
        auto &allEntry = opFastMath[spelled];
        if (allEntry.boundary.empty())
          allEntry.boundary = boundary.str();
        allEntry.operations.insert(opName);
        if ((flags & approxMask) != FMF::none) {
          auto &apEntry = approxFastMath[spelled];
          if (apEntry.boundary.empty())
            apEntry.boundary = boundary.str();
          apEntry.operations.insert(opName);
        }
      }
    });
  }

  llvm::json::Object toJSON(const Exit &exit) const {
    using llvm::json::Array;
    using llvm::json::Object;
    Array bindingItems, deviationItems, fastMathItems, irPerms;
    for (const auto &[key, info] : bindings) {
      Array ops(info.operations);
      Object item;
      std::string citation;
      auto it = exit.semanticReferences.find(key.reference);
      if (it != exit.semanticReferences.end()) {
        llvm::StringRef reasonOverride =
            (key.value != it->second.effective && it->second.reason.empty() &&
             key.source == "author")
                ? llvm::StringRef("Explicit author attribute in IR")
                : llvm::StringRef{};
        item = it->second.toJSON(key.value, key.source, reasonOverride);
        citation = it->second.citation;
      } else {
        item = Object{{"id", key.reference},
                      {"scope", ""},
                      {"concept", ""},
                      {"reference_default", ""},
                      {"citation", ""},
                      {"effective", key.value},
                      {"deviation", false},
                      {"source", key.source},
                      {"downstream_option", key.attribute},
                      {"reason", ""},
                      {"manual_paths", Array{}}};
      }
      item["attribute"] = key.attribute;
      item["boundary"] = info.boundary;
      item["operations"] = Array(ops);
      bool deviates = item.getBoolean("deviation").value_or(false);
      if (deviates)
        deviationItems.push_back(Object(item));
      if (!isStrictSemanticValue(key.value) &&
          (info.hasNonFunctionOp ||
           (deviates &&
            (key.source == "author" || key.source == "configuration")))) {
        irPerms.push_back(Object{{"kind", "semantic"},
                                 {"id", key.reference},
                                 {"permission", key.attribute + "=" + key.value},
                                 {"operations", std::move(ops)},
                                 {"boundary", info.boundary},
                                 {"source", key.source},
                                 {"citation", citation}});
      }
      bindingItems.push_back(std::move(item));
    }
    for (const auto &[spelled, info] : opFastMath) {
      fastMathItems.push_back(Object{
          {"flags", spelled},
          {"operations", Array(info.operations)},
          {"boundary", info.boundary},
          {"citation", "LLVM LangRef: Fast-Math Flags"}});
    }
    for (const auto &[spelled, info] : approxFastMath) {
      irPerms.push_back(Object{
          {"kind", "fastmath"},
          {"permission", "fastmath<" + spelled + ">"},
          {"operations", Array(info.operations)},
          {"boundary", info.boundary},
          {"source", "ir"},
          {"citation", "LLVM LangRef: Fast-Math Flags"}});
    }
    for (const auto &[mode, info] : opDenormal) {
      irPerms.push_back(Object{
          {"kind", "denormal"},
          {"permission", "denormal-fp-math=" + mode},
          {"operations", Array(info.operations)},
          {"boundary", info.boundary},
          {"source", "ir"},
          {"citation", "LLVM LangRef: denormal-fp-math (output,input)"}});
    }
    return Object{
        {"exit", exit.name},
        {"fastmath",
         mlir::arith::stringifyFastMathFlags(exit.numerical.defaultFastMath)},
        {"denormal_mode",
         funcDenormal ? funcDenormal->str()
                      : exit.numerical.defaultDenormal.str()},
        {"bindings", std::move(bindingItems)},
        {"deviations", std::move(deviationItems)},
        {"operation_fastmath", std::move(fastMathItems)},
        {"ir_permissions", std::move(irPerms)}};
  }
};
} // namespace

struct Session::Impl {
  Impl(std::shared_ptr<const Compiler::Definition> definition, const Exit &exit,
       std::function<void(llvm::json::Object)> publishNumericalPermissions)
      : definition(std::move(definition)), exit(exit),
        publishNumericalPermissions(std::move(publishNumericalPermissions)) {}

  std::shared_ptr<const Compiler::Definition> definition;
  const Exit &exit;
  std::function<void(llvm::json::Object)> publishNumericalPermissions;
  std::unique_ptr<mlir::MLIRContext> ownedContext;
  mlir::MLIRContext *context;
  std::vector<ExecutableStage> stages;
  Bounds prepared;

  llvm::Expected<size_t> past(llvm::StringRef name) const {
    if (!name.contains('@'))
      return createStringError("expected node@boundary, got " + name);
    for (size_t i = 0; i < stages.size(); ++i)
      if (stages[i].spec.name == name)
        return i + 1;
    return createStringError("unknown stage '" + name + "' for exit " +
                             exit.name);
  }

  llvm::Expected<Bounds> bounds(const StageRange &range) const {
    Bounds result{0, stages.size()};
    if (range.after) {
      auto i = past(*range.after);
      if (!i)
        return i.takeError();
      result.begin = *i;
    }
    if (range.through) {
      auto i = past(*range.through);
      if (!i)
        return i.takeError();
      result.end = *i;
    }
    if (result.end < result.begin)
      return createStringError("stop stage precedes resume stage for exit " +
                               exit.name);
    return result;
  }

  llvm::Error checkBoundary(const ExecutableStage &stage,
                            ModuleOp module) const {
    if (mlir::failed(stage.spec.verifyOutput(module)))
      return createStringError(exit.name + ": invalid IR at output boundary '" +
                               stage.spec.name + "'");
    return llvm::Error::success();
  }

  llvm::Error run(ModuleOp module, Bounds bounds, Observer observe) {
    if (bounds.begin < prepared.begin || bounds.end > prepared.end)
      return createStringError("requested stage outside the prepared session range");
    if (!module || module.getContext() != context)
      return createStringError(exit.name +
                               ": module must belong to the session context");
    if (mlir::failed(mlir::verify(module)))
      return createStringError(exit.name + ": invalid input module");
    std::optional<NumericalPermissionCollector> permCollector;
    if (publishNumericalPermissions)
      permCollector.emplace();
    if (bounds.begin) {
      if (auto error = checkBoundary(stages[bounds.begin - 1], module))
        return error;
      if (mlir::failed(detail::verifyDecisionCheckpoint(
              llvm::ArrayRef(exit.stages).take_front(bounds.begin), module)))
        return createStringError("invalid decision state at checkpoint " +
                                 stages[bounds.begin - 1].spec.name);
      if (permCollector)
        permCollector->observe(stages[bounds.begin - 1].spec.name, module);
    } else {
      if ((definition->frontend.verifyInput &&
           mlir::failed(definition->frontend.verifyInput(module))) ||
          (exit.verifyInput && mlir::failed(exit.verifyInput(module))))
        return createStringError(
            exit.name +
            ": module does not satisfy the frontend input boundary");
      if (permCollector)
        permCollector->observe("input", module);
      if (observe)
        if (auto error = observe("input", module))
          return error;
    }

    for (size_t i = bounds.begin; i < bounds.end; ++i) {
      ExecutableStage &stage = stages[i];
      if (mlir::failed(stage.passes->run(module)))
        return createStringError(exit.name + ": lowering failed in stage '" +
                                 stage.spec.name + "'");
      if (auto error = checkBoundary(stage, module))
        return error;
      if (permCollector)
        permCollector->observe(stage.spec.name, module);
      if (observe)
        if (auto error = observe(stage.spec.name, module))
          return error;
    }
    if (permCollector)
      publishNumericalPermissions(permCollector->toJSON(exit));
    return llvm::Error::success();
  }
};

Session::Session(std::unique_ptr<Impl> impl) : impl(std::move(impl)) {}
Session::~Session() = default;
mlir::MLIRContext &Session::context() { return *impl->context; }

void Session::printPipeline(llvm::raw_ostream &output) const {
  for (const ExecutableStage &stage : impl->stages) {
    if (!stage.passes)
      continue;
    output << stage.spec.name << ": ";
    stage.passes->printAsTextualPipeline(output);
    output << '\n';
  }
}

llvm::Expected<std::unique_ptr<Session>>
Session::create(std::shared_ptr<const Compiler::Definition> definition,
                const Exit &exit, mlir::MLIRContext *external,
                const SessionOptions &options, const StageRange &range) {
  auto state = std::make_unique<Impl>(std::move(definition), exit,
                                      options.publishNumericalPermissions);
  const Frontend &frontend = state->definition->frontend;
  mlir::DialectRegistry dialects;
  if (frontend.registerDialects)
    frontend.registerDialects(dialects);
  if (exit.registerDialects)
    exit.registerDialects(dialects);
  if (external) {
    external->appendDialectRegistry(dialects);
    state->context = external;
  } else {
    state->ownedContext = std::make_unique<mlir::MLIRContext>(dialects);
    state->context = state->ownedContext.get();
  }
  for (const Stage &stage : exit.stages)
    state->stages.push_back({stage, nullptr});
  auto bounds = state->bounds(range);
  if (!bounds)
    return bounds.takeError();
  state->prepared = *bounds;
  for (size_t i = bounds->begin; i < bounds->end; ++i) {
    const Stage &stage = state->stages[i].spec;
    auto passes = std::make_unique<mlir::PassManager>(
        state->context, ModuleOp::getOperationName());
    passes->enableVerifier();
    for (const PassGroup &group : stage.groups) {
      if (group.buildPatterns) {
        group.buildPatterns(*passes, options.observePattern);
        continue;
      }
      auto observe = group.isRequired()
                         ? decltype(options.observeContribution){}
                         : options.observeContribution;
      std::shared_ptr<std::optional<mlir::OperationFingerPrint>> before;
      if (observe && group.defaultEnabled()) {
        before = std::make_shared<std::optional<mlir::OperationFingerPrint>>();
        passes->addPass(std::make_unique<ObserveIR>(
            [before](ModuleOp m) { before->emplace(m); }));
      }
      const BuildPasses *build = &group.builder();
      BuildPasses observed;
      if (group.decision() && (options.observeDecision || options.publishSelection)) {
        observed = group.decision()->builder(options.observeDecision, options.publishSelection);
        build = &observed;
      }
      if (group.defaultEnabled())
        if (auto error = (*build)(*passes))
          return createStringError(exit.name + "/" + stage.name + " " +
                                   group.name() + ": " +
                                   llvm::toString(std::move(error)));
      if (observe) {
        passes->addPass(std::make_unique<ObserveIR>(
            [observe, before, id = group.name().str(),
             at = stage.name](ModuleOp m) {
              observe(id, at, bool(before),
                      before &&
                          before->value() != mlir::OperationFingerPrint(m));
            }));
      }
    }
    state->stages[i].passes = std::move(passes);
  }
  return std::unique_ptr<Session>(new Session(std::move(state)));
}

llvm::Error Session::lower(ModuleOp module, const StageRange &range,
                           Observer observe) {
  auto bounds = impl->bounds(range);
  if (!bounds)
    return bounds.takeError();
  Diagnostics diagnostics(context(), !impl->ownedContext);
  return diagnostics.finish(impl->run(module, *bounds, observe));
}

llvm::Expected<Artifact> Session::compile(llvm::MemoryBufferRef input,
                                          const StageRange &range,
                                          IRFormat format, Observer observe) {
  auto bounds = impl->bounds(range);
  if (!bounds)
    return bounds.takeError();
  auto read = [&]() -> llvm::Expected<mlir::OwningOpRef<ModuleOp>> {
    Diagnostics diagnostics(context(), !impl->ownedContext);
    auto module = range.after
                      ? importMLIR(input, context())
                      : impl->definition->frontend.import(input, context());
    if (!module)
      return diagnostics.finish(module.takeError());
    if (auto error = diagnostics.finish(llvm::Error::success()))
      return error;
    return module;
  };
  auto module = read();
  if (!module)
    return module.takeError();
  return compile(std::move(*module), range, format, observe);
}

llvm::Expected<Artifact> Session::compile(mlir::OwningOpRef<ModuleOp> module,
                                          const StageRange &range,
                                          IRFormat format, Observer observe) {
  if (auto error = lower(module.get(), range, observe))
    return error;
  Diagnostics diagnostics(context(), !impl->ownedContext);
  Artifact bytes;
  llvm::raw_svector_ostream output(bytes);
  auto error = range.through ? writeIR(module.get(), format, output)
                             : impl->exit.printer.emit(module.get(), output);
  if (auto result = diagnostics.finish(std::move(error)))
    return result;
  return bytes;
}

llvm::Error Session::writeIR(ModuleOp module, IRFormat format,
                             llvm::raw_ostream &output) {
  if (format == IRFormat::Bytecode) {
    if (mlir::failed(mlir::writeBytecodeToFile(module, output)))
      return createStringError("failed to write MLIR bytecode");
  } else {
    module.print(output, mlir::OpPrintingFlags().enableDebugInfo());
    output << '\n';
  }
  return llvm::Error::success();
}
