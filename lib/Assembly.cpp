#include "BoundaryPatterns.h"
#include "DecisionProgram.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Transforms/DialectConversion.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VersionTuple.h"
#include <cmath>
#include <set>

using namespace compilerinfra;
using llvm::createStringError;
using llvm::json::Array;
using llvm::json::Object;

void Assembly::bind(llvm::StringRef id, void (*registerUnit)(Unit &)) {
  auto entry = units.try_emplace(id.str(), id.str());
  registerUnit(entry.first->second);
}

llvm::StringRef compilerinfra::spelling(ParityStatus status) {
  switch (status) {
  case ParityStatus::Implemented:
    return "implemented";
  case ParityStatus::Unsupported:
    return "unsupported";
  case ParityStatus::Todo:
    return "todo";
  }
  llvm_unreachable("invalid ParityStatus");
}

llvm::json::Object ResolvedSemanticReference::toJSON(
    llvm::StringRef effectiveOverride, llvm::StringRef sourceOverride,
    llvm::StringRef reasonOverride) const {
  llvm::StringRef eff =
      effectiveOverride.empty() ? llvm::StringRef(effective) : effectiveOverride;
  llvm::StringRef src =
      sourceOverride.empty() ? llvm::StringRef(source) : sourceOverride;
  llvm::StringRef rsn =
      reasonOverride.empty() ? llvm::StringRef(reason) : reasonOverride;
  Array manual;
  for (const auto &path : manualPaths)
    manual.emplace_back(path);
  return Object{{"manual_paths", std::move(manual)},
                {"id", id},
                {"scope", scope},
                {"concept", upstreamConcept},
                {"reference_default", referenceDefault},
                {"citation", citation},
                {"effective", eff.str()},
                {"deviation", deviates(eff)},
                {"source", src.str()},
                {"downstream_option", downstreamOption},
                {"reason", rsn.str()}};
}

llvm::Error TargetProfile::bindSemantic(mlir::Operation *op, llvm::StringRef attribute,
                                        llvm::StringRef reference) const {
  auto entry = semanticDefaults.find(reference.str());
  if (entry == semanticDefaults.end())
    return createStringError("unregistered semantic default: " + reference);
  mlir::Builder b(op->getContext());
  mlir::NamedAttrList bindings(op->getAttrOfType<mlir::DictionaryAttr>("ci.semantics"));
  auto value = op->getAttrOfType<mlir::StringAttr>(attribute);
  if (!value && op->hasAttr(attribute))
    return createStringError("expected string semantic attribute: " + attribute);
  if (auto previous = llvm::dyn_cast_if_present<mlir::DictionaryAttr>(bindings.get(attribute));
      previous && previous.get("value") == value && previous.getAs<mlir::StringAttr>("reference") == reference)
    return llvm::Error::success();
  auto source = value ? "author" : entry->second.source;
  if (!value) {
    value = b.getStringAttr(entry->second.value);
    op->setAttr(attribute, value);
  }
  bindings.set(attribute, b.getDictionaryAttr({
      b.getNamedAttr("reference", b.getStringAttr(reference)),
      b.getNamedAttr("source", b.getStringAttr(source)), b.getNamedAttr("value", value)}));
  op->setAttr("ci.semantics", b.getDictionaryAttr(bindings));
  return llvm::Error::success();
}

namespace {
std::string field(const Object &obj, llvm::StringRef key) {
  return obj.getString(key)->str();
}

struct Components {
  std::map<std::string, std::map<std::string, ImplementationContract>>
      contracts;
  std::map<std::string, std::function<Object()>> probes;
  std::map<std::string, const Located<Boundary> *> boundaries;
  std::map<std::string, const Located<ExitImplementation> *> exits;
  std::map<std::string, Located<Contribution>> contributions;
  std::map<std::string, PatternContribution> patterns;
  std::map<std::string, Located<FamilyBinding>> families;
  std::map<std::string, Located<Strategy>> strategies;
  std::map<std::string, Located<Realizer>> realizers;
  std::map<std::string, Located<CostModel>> costModels;
  std::map<std::string, Located<CapabilityDeclaration>> capabilities;
  std::map<std::string, std::vector<Located<ParityDeclaration>>> parity;
  Object catalog;
  std::map<std::string, SemanticReference> semantics;
  llvm::Error record(const std::string &name, const std::string &unit,
                     const std::string &at, llvm::StringRef kind,
                     const SourceRef &source) {
    if (llvm::sys::path::is_absolute(source.file) ||
        llvm::sys::path::is_absolute(source.file,
                                     llvm::sys::path::Style::windows_backslash))
      return createStringError(
          unit +
          ": registration needs a source-relative or @generated location");
    if (catalog.get(name))
      return createStringError("duplicate registration " + name + " in " +
                               unit);
    catalog[name] = Object{{"unit", unit},
                           {"at", at},
                           {"kind", kind},
                           {"file", source.file},
                           {"line", source.line}};
    return llvm::Error::success();
  }
};

llvm::Error collect(const Object &manifest, const Unit &u, Components &c) {
  const Object &units = *manifest.getObject("units");
  auto owner = field(*units.getObject(u.id), "owner");
  auto node = llvm::StringRef(owner).rsplit('/').second.str();
  bool exitUnit = llvm::StringRef(owner).starts_with("exits/");
  auto *n = manifest.getObject(exitUnit ? "exits" : "nodes")->getObject(node);
  auto local = [&](llvm::StringRef at) {
    if (!n || owner != field(*units.getObject(field(*n, "unit")), "owner"))
      return false;
    for (auto &b : *n->getArray("boundaries"))
      if (at == node + "@" + b.getAsString()->str())
        return true;
    return false;
  };
  for (auto &[ref, source] : u.semantics) {
    auto id = u.qualify(ref.name);
    if (ref.name.empty() || !ref.resolve)
      return createStringError(id + ": invalid semantic reference");
    if (auto err = c.record(id, u.id, owner, "semantic_reference", source))
      return err;
    c.semantics.emplace(id, ref);
  }
  for (auto &b : u.boundaries) {
    auto at = node + "@" + b.value.name;
    if (!local(at) || !b.value.verify ||
        llvm::any_of(b.value.gate.dynamicOps, [](const auto &entry) {
          return entry.first.empty() || !entry.second;
        }))
      return createStringError(u.id + ": invalid boundary implementation " +
                               at);
    if (auto e = c.record(at, u.id, at, "boundary", b.source))
      return e;
    Object gate;
    auto list = [&](llvm::StringRef key, const auto &values) {
      if (!values.empty())
        gate[key] = Array(values);
    };
    list("allowed_dialects", b.value.gate.allowedDialects);
    list("illegal_dialects", b.value.gate.illegalDialects);
    list("illegal_ops", b.value.gate.illegalOps);
    Array dynamicOps;
    for (const auto &[op, _] : b.value.gate.dynamicOps)
      dynamicOps.emplace_back(op);
    if (!dynamicOps.empty())
      gate["dynamic_ops"] = std::move(dynamicOps);
    if (!gate.empty())
      (*c.catalog.getObject(at))["dialect_gate"] = std::move(gate);
    if (b.value.dependentDialects)
      (*c.catalog.getObject(at))["dependent_dialects"] =
          detail::declaredDialectNames(b.value.dependentDialects);
    c.boundaries[at] = &b;
  }
  if (u.exit) {
    const auto &term = u.exit->value.terminal;
    bool validTerminal =
        term.mode == TerminalPrinter::Mode::LLVMIR
            ? term.operations.empty()
            : (bool(term.package) && !term.operations.empty());
    if (owner != "exits/" + node || u.id != field(*n, "unit") || !validTerminal)
      return createStringError(u.id + ": invalid exit implementation");
    auto at = field(*manifest.getObject("exits")->getObject(node), "at");
    if (auto e = c.record(owner, u.id, at, "exit", u.exit->source))
      return e;
    c.exits[node] = &*u.exit;
  }
  for (auto &[localName, probe] : u.dependencyProbes) {
    if (!exitUnit || !probe ||
        !c.probes.emplace(u.qualify(localName), probe).second)
      return createStringError(u.id + ": invalid dependency probe " +
                               localName);
  }
  for (auto &[rawImpl, where] : u.implementations) {
    ImplementationContract impl = rawImpl;
    populateTypedContractSummaries(impl);
    if (!exitUnit || impl.name.empty() || impl.operation.empty() ||
        impl.symbol.empty() || impl.operands.empty() || impl.layout.empty() ||
        impl.accumulator.empty() || impl.effects.empty() ||
        impl.numerical.empty() || impl.estimator.empty() ||
        (!impl.verify && !impl.typed) || !impl.available)
      return createStringError(u.id + ": incomplete implementation " +
                               impl.name);
    if (impl.source == ImplementationSource::External &&
        impl.dependencies.empty())
      return createStringError(
          u.id + ": external implementation needs a declared dependency: " +
          impl.name);
    if ((impl.source == ImplementationSource::Runtime) !=
        !impl.resource.empty())
      return createStringError(
          u.id + ": only runtime implementations bind a kernel resource: " +
          impl.name);
    auto id = u.qualify(impl.name);
    if (auto e = c.record(
            id, u.id,
            node + "@" + n->getArray("boundaries")->back().getAsString()->str(),
            "implementation", where))
      return e;
    auto &item = *c.catalog.getObject(id);
    item["operation"] = impl.operation;
    item["symbol"] = impl.symbol;
    if (!impl.resource.empty())
      item["resource"] = impl.resource;
    item["source"] = impl.source == ImplementationSource::Builtin ? "builtin"
                     : impl.source == ImplementationSource::Runtime
                         ? "runtime"
                         : "external";
    item["reuse"] = spelling(impl.minimum).str();
    item["typed_contract"] = impl.typed.has_value();
    item["operands"] = impl.operands;
    item["layout"] = impl.layout;
    item["accumulator"] = impl.accumulator;
    item["effects"] = impl.effects;
    item["numerical"] = impl.numerical;
    item["estimator"] = impl.estimator;
    item["cost_parameters"] = Array(impl.costParameters);
    item["dependencies"] = Array(impl.dependencies);
    c.contracts[node].emplace(id, std::move(impl));
  }
  for (auto &[v, s] : u.contributions) {
    auto id = u.qualify(v.name);
    if (!local(v.at) || !v.build)
      return createStringError(id + ": invalid attachment " + v.at);
    if (auto e = c.record(id, u.id, v.at, "contribution", s))
      return e;
    c.contributions.emplace(id, Located<Contribution>{v, s});
  }
  for (const auto &[set, source] : u.patterns) {
    auto id = u.qualify(set.name);
    bool conversion = set.kind == PatternKind::Conversion;
    if (!local(set.at) || set.name.empty() || !set.populate ||
        (!conversion && !set.dynamicOps.empty()) ||
        llvm::any_of(set.dynamicOps, [](const auto &entry) {
          return entry.first.empty() || !entry.second;
        }))
      return createStringError(id + ": invalid pattern set at " + set.at);
    if (auto err = c.record(id, u.id, set.at, "pattern", source))
      return err;
    auto &item = *c.catalog.getObject(id);
    item["pattern_kind"] = conversion ? "conversion" : "rewrite";
    item["operations_by_exit"] = Object{};
    Array dynamicOps;
    for (const auto &[op, _] : set.dynamicOps)
      dynamicOps.emplace_back(op);
    if (!dynamicOps.empty())
      item["dynamic_ops"] = std::move(dynamicOps);
    if (set.dependentDialects)
      item["dependent_dialects"] =
          detail::declaredDialectNames(set.dependentDialects);
    c.patterns.emplace(id, set).first->second.name = id;
  }
  for (auto &[v, s] : u.families) {
    auto id = u.qualify(v.family.name);
    if (!local(v.decideAt) || !local(v.materializeAt) || !v.family.applies ||
        !v.family.read || !v.family.write || !v.family.verify)
      return createStringError(id + ": invalid decision family");
    if (auto e = c.record(id, u.id, v.decideAt, "family", s))
      return e;
    (*c.catalog.getObject(id))["materialize_at"] = v.materializeAt;
    auto copy = v;
    copy.family.name = id;
    c.families.emplace(id, Located<FamilyBinding>{copy, s});
  }
  for (auto &[v, s] : u.strategies) {
    auto id = u.qualify(v.name);
    if (bool(v.propose) == bool(v.enumerate))
      return createStringError(id + ": declare exactly one proposal interface");
    if (auto e = c.record(id, u.id, "", "strategy", s))
      return e;
    c.strategies.emplace(id, Located<Strategy>{v, s});
  }
  for (auto &[v, s] : u.costModels) {
    auto prefix=field(*units.getObject(u.id),"directory")+"/cost/";
    llvm::SmallString<128> path(s.file);
    llvm::sys::path::remove_dots(path,true);
    if (!llvm::StringRef(u.id).starts_with("plugin/") &&
        !llvm::StringRef(path).starts_with(prefix))
      return createStringError(u.id + ": cost model must register from " +
                               prefix + "; got " + s.file);
    auto id = u.qualify(v.name);
    if (!v.estimate || v.version.empty())
      return createStringError(id + ": missing estimator or version");
    auto owner = field(*manifest.getObject("units")->getObject(u.id), "owner");
    bool localEstimate = llvm::StringRef(owner).starts_with("exits/");
    if (!localEstimate && !llvm::StringRef(owner).starts_with("levels/"))
      return createStringError(id + ": estimators belong to nodes and exits");
    if (auto err = c.record(
            id, u.id, "", localEstimate ? "local_estimator" : "cost_model", s))
      return err;
    (*c.catalog.getObject(id))["version"] = v.version;
    auto copy = v;
    copy.name = id;
    c.costModels.emplace(id, Located<CostModel>{std::move(copy), s});
  }
  for (auto &[v, s] : u.realizers) {
    auto id = u.qualify(v.name);
    if (!v.apply)
      return createStringError(id + ": missing realizer implementation");
    if (auto e = c.record(id, u.id, "", "realizer", s))
      return e;
    c.realizers.emplace(id, Located<Realizer>{v, s});
  }
  for (auto &[cap, s] : u.capabilities) {
    if (exitUnit || cap.name.empty() || cap.summary.empty())
      return createStringError(u.id + ": invalid node capability declaration " +
                               cap.name);
    auto id = u.qualify(cap.name);
    if (auto e = c.record(id, u.id, node, "capability", s))
      return e;
    auto &item = *c.catalog.getObject(id);
    item["category"] = cap.category;
    item["summary"] = cap.summary;
    item["node"] = node;
    c.capabilities.emplace(id, Located<CapabilityDeclaration>{cap, s});
  }
  for (auto &[p, s] : u.parity) {
    if (!exitUnit || p.capability.empty() || p.architecture.empty())
      return createStringError(u.id + ": invalid parity declaration");
    if (p.status == ParityStatus::Unsupported && p.reason.empty())
      return createStringError(u.id + ": unsupported parity for " +
                               p.capability + " requires a reason");
    if (p.status == ParityStatus::Implemented && p.bindings.empty())
      return createStringError(u.id + ": implemented parity for " +
                               p.capability + " requires bound components");
    c.parity[node].push_back(Located<ParityDeclaration>{p, s});
  }
  return llvm::Error::success();
}

Object settings(const Object &config, llvm::StringRef scope,
                llvm::StringRef name) {
  if (auto *group = config.getObject(scope))
    if (auto *entry = group->getObject(name))
      return *entry;
  return {};
}
Object mergedField(const Object &base, const Object &over,
                   llvm::StringRef name) {
  Object result;
  for (auto *scope : {&base, &over})
    if (auto *items = scope->getObject(name))
      for (auto &[key, val] : *items)
        result[key] = val;
  return result;
}

llvm::Error orderContributions(const Components &c, const std::string &at,
                               std::vector<std::string> &ordered) {
  std::set<std::string> todo;
  for (auto &[id, reg] : c.contributions)
    if (reg.value.at == at)
      todo.insert(id);
  while (!todo.empty()) {
    auto ready = todo.end();
    for (auto it = todo.begin(); it != todo.end(); ++it) {
      const auto &v = c.contributions.at(*it).value;
      bool wait = false;
      for (auto *deps : {&v.after, &v.afterIfPresent})
        for (auto &dep : *deps) {
          auto other = c.contributions.find(dep);
          if (other == c.contributions.end() && deps == &v.afterIfPresent)
            continue;
          if (other == c.contributions.end() || other->second.value.at != at)
            return createStringError(*it + ": invalid ordering dependency " +
                                     dep);
          wait |= todo.count(dep) != 0;
        }
      if (!wait) {
        ready = it;
        break;
      }
    }
    if (ready == todo.end())
      return createStringError("contribution order cycle at " + at);
    ordered.push_back(*ready);
    todo.erase(ready);
  }
  return llvm::Error::success();
}

llvm::Expected<DecisionChoice> choiceFor(const Object &settings,
                                         const std::string &id) {
  auto *obj = settings.getObject(id);
  if (!obj || !obj->getArray("strategies") || !obj->getString("realizer"))
    return createStringError(
        "configuration must select strategies and a realizer for " + id);
  DecisionChoice result;
  for (auto key : {"model", "candidate"})
    if (obj->get(key) && !obj->getString(key))
      return createStringError(id + ": expected a component name for " + key);
  result.model = obj->getString("model").value_or("").str();
  result.candidate = obj->getString("candidate").value_or("").str();
  if (obj->get("uncertainty")) {
    auto v = obj->getNumber("uncertainty");
    if (!v || !std::isfinite(*v) || *v < 0)
      return createStringError(id + ": invalid relative uncertainty threshold");
    result.uncertainty = *v;
  }
  result.realizer = field(*obj, "realizer");
  for (auto &v : *obj->getArray("strategies")) {
    if (!v.getAsString())
      return createStringError("expected a strategy name for " + id);
    result.strategies.push_back(v.getAsString()->str());
  }
  return result;
}

llvm::Error checkConfiguration(const Object &config, const Object &manifest,
                               const Components &c) {
  for (auto &[group, entries] : config) {
    if (group == "plugins" || group == "disabled_plugins")
      continue;
    if (group == "reuse") {
      auto v = entries.getAsString();
      if (v != "native" && v != "vendor" && v != "library")
        return createStringError("reuse must be native, vendor or library");
      continue;
    }
    if (group == "numerical") {
      if (!entries.getAsObject())
        return createStringError("numerical configuration must be an object");
      auto parsed = NumericalOptions::parse(*entries.getAsObject());
      if (!parsed)
        return parsed.takeError();
      continue;
    }
    if ((group != "nodes" && group != "exits") || !entries.getAsObject())
      return createStringError("unknown configuration section " + group.str());
    for (auto &[key, value] : *entries.getAsObject()) {
      auto *declaration = manifest.getObject(group)->getObject(key);
      if (!declaration || !value.getAsObject())
        return createStringError("invalid scope " + key.str());
      for (auto &[kind, items] : *value.getAsObject()) {
        if (group == "exits" && kind == "reuse") {
          auto v = items.getAsString();
          if (v != "native" && v != "vendor" && v != "library")
            return createStringError("reuse must be native, vendor or library");
          continue;
        }
        if (!items.getAsObject() ||
            (kind != "optimizations" && kind != "decisions" &&
             (kind != "options" || group != "exits")))
          return createStringError("invalid configuration field " + key.str() +
                                   "/" + kind.str());
        if (kind == "options")
          continue;
        for (auto &[id, item] : *items.getAsObject()) {
          auto *component = c.catalog.getObject(id);
          // A derived handle can disable a plugin after configuring one of
          // its switches. Retain the setting for a subsequent re-enable.
          if (!component && llvm::StringRef(id).starts_with("plugin/") &&
              ((kind == "optimizations" && item.getAsBoolean()) ||
               (kind == "decisions" && item.getAsObject()))) {
            auto disabled = config.getArray("disabled_plugins");
            auto plugin = llvm::StringRef(id).drop_front(7).split("::").first;
            if (disabled &&
                llvm::is_contained(*disabled, llvm::json::Value(plugin)))
              continue;
          }
          auto componentKind = component ? field(*component, "kind") : "";
          if ((kind == "decisions" ? componentKind != "family"
                                   : componentKind != "contribution" &&
                                         componentKind != "pattern") ||
              (kind == "optimizations" && !item.getAsBoolean()))
            return createStringError("invalid configuration for " + id.str());
          auto at = field(*component, "at");
          bool inherited = group == "nodes" && kind == "decisions" &&
                           !llvm::StringRef(at).starts_with(key.str() + "@");
          if (inherited) {
            auto *choice = item.getAsObject();
            auto source = llvm::StringRef(at).split('@').first;
            auto attachment = declaration->getString("at").value();
            auto onPath = [&](llvm::StringRef boundary) {
              return llvm::any_of(
                  *declaration->getArray("path"),
                  [&](const auto &v) { return v.getAsString() == boundary; });
            };
            if (attachment.split('@').first == source && onPath(at) &&
                !onPath(field(*component, "materialize_at")) && choice &&
                choice->size() == 1 && choice->getString("realizer"))
              continue;
          }
          if (group == "nodes"
                  ? !llvm::StringRef(at).starts_with(key.str() + "@")
                  : !llvm::any_of(
                        *declaration->getArray("path"),
                        [&](const auto &v) { return v.getAsString() == at; }))
            return createStringError(id.str() + " is outside " + key.str());
        }
      }
    }
  }
  return llvm::Error::success();
}

using FamilyBindings = std::map<std::string, std::string>;
// One attachment contract for both child representations and exits. Compute it
// independently of exit traversal so unused nodes have meaningful status too.
llvm::Expected<FamilyBindings> bindAttachment(const Components &c,
                                              const Object &units,
                                              const Object &branch,
                                              const Object &options) {
  FamilyBindings result;
  auto attachment = field(branch, "at");
  if (attachment == "entry")
    return result;
  auto owner = field(*units.getObject(field(branch, "unit")), "owner");
  auto path = branch.getArray("path");
  auto includes = [&](const std::string &b) {
    return llvm::any_of(*path,
                        [&](const auto &v) { return v.getAsString() == b; });
  };
  for (const auto &[id, f] : c.families) {
    if (llvm::StringRef(f.value.decideAt).split('@').first !=
            llvm::StringRef(attachment).split('@').first ||
        !includes(f.value.decideAt) || includes(f.value.materializeAt))
      continue;
    std::vector<std::string> choices;
    for (const auto &[rid, r] : c.realizers) {
      if (r.value.family == id &&
          field(*units.getObject(field(*c.catalog.getObject(rid), "unit")),
                "owner") == owner)
        choices.push_back(rid);
    }
    auto *decisions = options.getObject("decisions");
    auto *explicitChoice = decisions ? decisions->getObject(id) : nullptr;
    if (explicitChoice && explicitChoice->getString("realizer") &&
        llvm::is_contained(choices, field(*explicitChoice, "realizer")))
      result[id] = field(*explicitChoice, "realizer");
    else if (!explicitChoice && choices.size() == 1)
      result[id] = choices.front();
    else
      return createStringError(owner + " at " + attachment +
                               (llvm::StringRef(owner).starts_with("exits/")
                                    ? ": needs an exit-private realizer for "
                                    : ": needs a node-private realizer for ") +
                               id);
  }
  return result;
}
} // namespace

llvm::Expected<Compiler> Assembly::link(const Object &manifest,
                                        const Object &config) const {
  Components components;
  std::map<std::string, std::string> invalidExits;
  for (auto &[id, unit] : units) {
    if (auto error = collect(manifest, unit, components)) {
      auto owner = field(*manifest.getObject("units")->getObject(id), "owner");
      if (!llvm::StringRef(owner).starts_with("exits/"))
        return std::move(error);
      invalidExits.emplace(owner.substr(6), llvm::toString(std::move(error)));
    }
  }
  auto &c = components;
  for (auto &[node, value] : *manifest.getObject("nodes"))
    for (auto &b : *value.getAsObject()->getArray("boundaries")) {
      auto at = node.str() + "@" + b.getAsString()->str();
      if (!c.boundaries.count(at))
        return createStringError("missing implementation of " + at);
    }
  for (auto &[id, binding] : c.families) {
    auto end = c.boundaries.find(binding.value.materializeAt);
    if (end == c.boundaries.end()) {
      auto unit = field(*c.catalog.getObject(id), "unit");
      auto owner =
          field(*manifest.getObject("units")->getObject(unit), "owner");
      auto message = id + ": unknown materialization boundary " +
                     binding.value.materializeAt;
      if (!llvm::StringRef(owner).starts_with("exits/"))
        return createStringError(message);
      invalidExits.emplace(owner.substr(6), message);
    }
  }
  auto attach = [&](const auto &entries) -> llvm::Error {
    for (auto &[id, v] : entries) {
      auto f = c.families.find(v.value.family);
      auto &unitMap = *manifest.getObject("units");
      auto *itemUnit =
          unitMap.getObject(field(*c.catalog.getObject(id), "unit"));
      auto owner = field(*itemUnit, "owner");
      if (f == c.families.end()) {
        auto message = id + ": unknown family " + v.value.family;
        if (!llvm::StringRef(owner).starts_with("exits/"))
          return createStringError(message);
        invalidExits.emplace(owner.substr(6), message);
        continue;
      }
      auto *familyUnit = unitMap.getObject(
          field(*c.catalog.getObject(v.value.family), "unit"));
      if (field(*itemUnit, "owner") != field(*familyUnit, "owner") &&
          !llvm::any_of(*itemUnit->getArray("allowed"), [&](const auto &key) {
            return field(*unitMap.getObject(*key.getAsString()), "owner") ==
                   field(*familyUnit, "owner");
          })) {
        auto message =
            id + ": family is outside unit ancestry: " + v.value.family;
        if (!llvm::StringRef(owner).starts_with("exits/"))
          return createStringError(message);
        invalidExits.emplace(owner.substr(6), message);
        continue;
      }
      (*c.catalog.getObject(id))["at"] = f->second.value.decideAt;
    }
    return llvm::Error::success();
  };
  if (auto e = attach(c.costModels))
    return std::move(e);
  for (auto &[id, model] : c.costModels) {
    auto *entry = c.catalog.getObject(id);
    auto owner = [&](const Object &item) {
      return field(*manifest.getObject("units")->getObject(field(item, "unit")),
                   "owner");
    };
    if (field(*entry, "kind") == "cost_model" &&
        (!c.families.count(model.value.family) ||
         owner(*entry) != owner(*c.catalog.getObject(model.value.family))))
      return createStringError(
          id + ": structural model must belong to its decision node");
  }
  for(const auto &[id,s]:c.strategies) {
    auto f=c.families.find(s.value.family);
    if(s.value.enumerate && f!=c.families.end() && !f->second.value.family.verifyCandidate)
      return createStringError(id+": enumerating strategies require verifyCandidate on "+s.value.family);
  }
  if (auto e = attach(c.strategies))
    return std::move(e);
  if (auto e = attach(c.realizers))
    return std::move(e);
  Object sharedConfig;
  for (auto &[k, v] : config)
    if (k != "exits")
      sharedConfig[k] = v;
  if (auto e = checkConfiguration(sharedConfig, manifest, c))
    return std::move(e);
  if (auto *overrides = config.get("exits")) {
    if (!overrides->getAsObject())
      return createStringError("expected exit configuration map");
    for (auto &[name, settings] : *overrides->getAsObject()) {
      if (!manifest.getObject("exits")->get(name)) {
        // A plugin may provide the entire exit. Its settings become active
        // again when a derived handle enables it.
        if (llvm::any_of(plugins, [&](const auto &p) {
              return !units.count("plugin/" + p.first) &&
                     !p.second.descriptor.attachAt.empty() &&
                     p.second.descriptor.owner == "exits/" + name.str();
            }))
          continue;
        return createStringError("unknown exit " + name.str());
      }
      Object exitConfig{{"exits", Object{{name, settings}}}};
      if (auto *disabled = config.get("disabled_plugins"))
        exitConfig["disabled_plugins"] = *disabled;
      if (auto err = checkConfiguration(exitConfig, manifest, c))
        invalidExits.emplace(name.str(), llvm::toString(std::move(err)));
    }
  }
  Frontend front;
  front.import = importMLIR;
  front.verifyInput = [](mlir::ModuleOp op) { return mlir::verify(op); };
  auto frontId =
      "frontend/" +
      field(*manifest.getObject("product")->getObject("frontend"), "language");
  front.registerDialects = units.at(frontId).dialects;
  if (units.at(frontId).input)
    front.verifyInput = units.at(frontId).input;
  Object selected;
  std::vector<Exit> exits;
  Object description;
  for (auto &[key, value] : manifest)
    if (key != "kernel_sources")
      description[key] = value;
  std::map<std::string, FamilyBindings> handoffs;
  auto bindBranch = [&](const std::string &name, Object &branch,
                        llvm::StringRef group) {
    auto at = field(branch, "at");
    if (at != "entry") {
      auto parent = llvm::StringRef(at).split('@').first;
      auto *declaration = description.getObject("nodes")->getObject(parent);
      if (auto failure = declaration->getString("error")) {
        branch["valid"] = false;
        branch["error"] = failure->str();
        return;
      }
    }
    auto result = bindAttachment(c, *manifest.getObject("units"), branch,
                                 settings(config, group, name));
    branch["valid"] = bool(result);
    if (result)
      handoffs[name] = std::move(*result);
    else
      branch["error"] = llvm::toString(result.takeError());
  };
  for (auto &level : *manifest.getArray("levels")) {
    for (auto &[name, n] : *description.getObject("nodes"))
      if (n.getAsObject()->getString("level") ==
          level.getAsObject()->getString("name"))
        bindBranch(name.str(), *n.getAsObject(), "nodes");
  }
  for (auto &[key, value] : *manifest.getObject("exits")) {
    std::string name = key.str();
    auto &e = *value.getAsObject();
    auto *status = description.getObject("exits")->getObject(key);
    bindBranch(name, *status, "exits");
    auto buildExit = [&]() -> llvm::Expected<Exit> {
      if (auto failure = status->getString("error"))
        return createStringError(failure->str());
      if (invalidExits.count(name))
        return createStringError(invalidExits.at(name));
      if (!c.exits.count(name))
        return createStringError("missing emitter for " + name);
      auto &implementation = c.exits.at(name)->value;
      auto overrides = settings(config, "exits", name);
      auto profile = std::make_shared<TargetProfile>();
      profile->name = name;
      auto options = mergedField({}, overrides, "options");
      if (implementation.capabilities) {
        auto facts = implementation.capabilities(options);
        if (!facts)
          return facts.takeError();
        *profile = std::move(*facts);
        profile->name = name;
      } else if (!options.empty())
        return createStringError(name + ": unsupported exit options");
      if (auto reuse = overrides.getString("reuse")) {
        profile->reuse = *reuse == "native"    ? Reuse::Native
                         : *reuse == "library" ? Reuse::Library
                                               : Reuse::Vendor;
      } else if (auto reuse = config.getString("reuse")) {
        profile->reuse = *reuse == "native"    ? Reuse::Native
                         : *reuse == "library" ? Reuse::Library
                                               : Reuse::Vendor;
      }
      if (auto *numCfg = config.getObject("numerical")) {
        auto parsed = NumericalOptions::parse(*numCfg);
        if (!parsed)
          return parsed.takeError();
        profile->numerical = *parsed;
      }
      if (auto *deps =
              manifest.getObject("product")->getArray("optional_dependencies"))
        for (auto &decl : *deps) {
          auto &d = *decl.getAsObject();
          if (field(d, "owner") != "exits/" + name)
            continue;
          auto probe = c.probes.find(field(d, "probe"));
          if (probe == c.probes.end())
            return createStringError("unregistered dependency probe " +
                                     field(d, "probe"));
          profile->dependencies.emplace(
              field(d, "id"), [decl = Object(d), run = probe->second]() {
                auto report = run();
                if (report.getBoolean("available").value_or(false)) {
                  auto expected =
                      decl.getString("version")->drop_front(2).split(",<");
                  auto installed = report.getString("version");
                  llvm::VersionTuple version, min, max;
                  if (!installed || version.tryParse(*installed) ||
                      min.tryParse(expected.first) || version < min ||
                      (!expected.second.empty() &&
                       (max.tryParse(expected.second) || version >= max))) {
                    report["available"] = false;
                    report["reason"] =
                        "runtime version outside " + field(decl, "version");
                  }
                }
                if (auto build = decl.getObject("build"))
                  report["build"] = Object(*build);
                return report;
              });
        }
      profile->implementations = c.contracts[name];
      for (auto &[id, i] : profile->implementations) {
        profile->implementationOps.insert(i.operation);
        auto est = c.costModels.find(i.estimator);
        if (est == c.costModels.end() ||
            field(*manifest.getObject("units")->getObject(
                      field(*c.catalog.getObject(i.estimator), "unit")),
                  "owner") != "exits/" + name)
          return createStringError(id + ": unknown exit-local estimator " +
                                   i.estimator);
        for (auto &dep : i.dependencies)
          if (!profile->dependencies.count(dep))
            return createStringError(id + ": unknown dependency " + dep);
      }
      if (!profile->services.calibrationProfile.empty()) {
        auto *all = manifest.getObject("calibrations");
        auto *profiles = all ? all->getObject(name) : nullptr;
        auto *doc =
            profiles ? profiles->getObject(profile->services.calibrationProfile)
                     : nullptr;
        if (!doc)
          return createStringError(name + ": missing installed calibration " +
                                   profile->services.calibrationProfile);
        if (auto error = profile->services.facts.loadCalibration(*doc))
          return std::move(error);
      }
      Exit t;
      t.name = name;
      t.dependencies = profile->dependencies;
      auto printer = implementation.terminal;
      if (printer.mode == TerminalPrinter::Mode::LLVMIR) {
        if (!printer.operations.empty())
          return createStringError(
              name + ": llvmir terminal printer must not declare print rules");
        for (auto &op : profile->implementationOps)
          if (!llvm::StringRef(op).starts_with("llvm."))
            return createStringError(
                name + ": llvmir implementation must target an llvm.* op: " +
                op);
      } else {
        if (!printer.package || printer.operations.empty() ||
            llvm::any_of(printer.operations, [](const auto &p) {
              return p.first.empty() || !p.second;
            }))
          return createStringError(name + ": incomplete terminal printer");
        for (auto &op : profile->implementationOps)
          if (!printer.operations.count(op))
            return createStringError(name + ": no print rule for " + op);
      }
      for (auto &[key, contract] : profile->implementations) {
        printer.implementationSymbols.emplace(key, contract.symbol);
        if (contract.source != ImplementationSource::Runtime)
          continue;
        auto *runtime = manifest.getObject("runtimes");
        auto owner = runtime->getString(name);
        auto *files = manifest.getObject("kernel_sources");
        auto text = files ? files->getString(contract.resource) : std::nullopt;
        auto unit = field(*c.catalog.getObject(key), "unit");
        llvm::StringRef plugin(unit);
        bool supplied = plugin.consume_front("plugin/") &&
                        plugins.at(plugin.str())
                            .descriptor.kernelSources.count(contract.resource);
        if (!text ||
            (!supplied &&
             (!owner || !llvm::StringRef(contract.resource)
                             .starts_with((*owner + "/kernels/").str()))))
          return createStringError(key + ": missing runtime kernel source " +
                                   contract.resource);
        printer.runtimeSources.emplace(key, text->str());
      }
      (*status)["terminal_mode"] =
          printer.mode == TerminalPrinter::Mode::LLVMIR ? "llvmir" : "rules";
      (*status)["strict_typed_terminal_attrs"] =
          printer.mode == TerminalPrinter::Mode::LLVMIR
              ? true
              : printer.forbidCodeStringAttrs;
      {
        unsigned declCount = 0, localCount = 0;
        Array customOps;
        for (const auto &[opName, rule] : printer.operations) {
          if (rule.kind() == PrintRule::Kind::Declarative)
            ++declCount;
          else if (rule.kind() == PrintRule::Kind::Local)
            ++localCount;
          else
            customOps.push_back(
                Object{{"operation", opName}, {"reason", rule.reason().str()}});
        }
        (*status)["print_rules"] = Object{
            {"declarative", declCount},
            {"local", localCount},
            {"custom_count", customOps.size()},
            {"custom", std::move(customOps)},
        };
      }
      t.printer = std::move(printer);
      std::set<std::string> owners{"exits/" + name};
      for (auto &eligible : *manifest.getObject("units")
                                 ->getObject(field(e, "unit"))
                                 ->getArray("allowed"))
        owners.insert(field(
            *manifest.getObject("units")->getObject(*eligible.getAsString()),
            "owner"));
      auto available = [&](const std::string &id) {
        auto unit = field(*c.catalog.getObject(id), "unit");
        return owners.count(
            field(*manifest.getObject("units")->getObject(unit), "owner"));
      };
      t.numerical = profile->numerical;
      Array references;
      for (const auto &[id, ref] : c.semantics) {
        if (!available(id))
          continue;
        auto choice = ref.resolve(*profile, options);
        if (!choice)
          continue;
        profile->semanticDefaults.emplace(id, *choice);
        ResolvedSemanticReference resolved{
            id,
            ref.scope,
            ref.upstreamConcept,
            ref.upstreamDefault,
            ref.citation,
            choice->value,
            choice->source,
            choice->downstreamOption,
            choice->reason,
            ref.manualPaths,
        };
        references.emplace_back(resolved.toJSON());
        t.semanticReferences.emplace(id, std::move(resolved));
      }
      (*status)["semantic_references"] = std::move(references);
      // Discover providers for this profile even if an optimization is off.
      std::map<std::string, std::vector<const PatternContribution *>>
          patternCatalog;
      std::map<std::string, detail::DecisionProgram> pending;
      std::set<std::string> chosen;
      FamilyBindings pathBindings;
      for (auto &b : *e.getArray("path")) {
        const auto &bindings =
            handoffs.at(b.getAsString()->split('@').first.str());
        pathBindings.insert(bindings.begin(), bindings.end());
      }
      std::string previousOwner;
      for (auto &b : *e.getArray("path")) {
        auto at = b.getAsString()->str();
        auto node = at.substr(0, at.find('@'));
        if (!c.boundaries.count(at))
          return createStringError("missing implementation of " + at);
        auto spec = c.boundaries.at(at)->value;
        auto wrap = [profile](ModelPasses build) -> BuildPasses {
          return [profile, build](mlir::OpPassManager &pm) {
            return build(pm, *profile);
          };
        };
        Stage stage;
        stage.name = at;
        if (node != previousOwner) {
          previousOwner = node;
          for (auto &[id, program] : pending) {
            program.materialize = true;
            stage.groups.push_back(PassGroup::forDecision(program));
          }
          pending.clear();
        }
        if (spec.lower)
          stage.groups.push_back(PassGroup::required(wrap(spec.lower)));
        auto owner = field(*manifest.getObject("units")->getObject(
                               field(*c.catalog.getObject(at), "unit")),
                           "owner");
        auto defaults = owner == "exits/" + name
                            ? Object{}
                            : settings(config, "nodes", node);
        auto opts = mergedField(defaults, overrides, "optimizations");
        std::vector<std::string> ordered;
        if (auto err = orderContributions(c, at, ordered))
          return std::move(err);
        for (auto &id : ordered) {
          auto &v = c.contributions.at(id).value;
          bool enabled = opts.getBoolean(id).value_or(v.enabled);
          if (enabled)
            chosen.insert(id);
          stage.groups.push_back(
              PassGroup::optimization(id, wrap(v.build), enabled));
        }
        auto patterns = std::make_shared<detail::BoundaryPatterns>(
            detail::BoundaryPatterns{at, spec.gate, {}, profile,
                                     spec.dependentDialects});
        for (const auto &[id, set] : c.patterns) {
          if (set.at != at || !available(id))
            continue;
          patternCatalog[at].push_back(&set);
          if (opts.getBoolean(id).value_or(set.enabled)) {
            patterns->enabled.push_back(set);
            chosen.insert(id);
          }
        }
        stage.verifyOutput = [verify = spec.verify, patterns](mlir::ModuleOp m) {
          if (mlir::failed(patterns->verify(m)))
            return mlir::failure();
          return verify(m, *patterns->profile);
        };
        if (!patterns->empty()) {
          auto group = PassGroup::required([patterns](mlir::OpPassManager &pm) {
            patterns->build(pm, {});
            return llvm::Error::success();
          });
          group.buildPatterns = [patterns](mlir::OpPassManager &pm,
                                          const PatternObserver &observe) {
            patterns->build(pm, observe);
          };
          stage.groups.push_back(std::move(group));
        }
        for (auto &[id, v] : c.families) {
          if (v.value.decideAt != at)
            continue;
          auto table = std::make_shared<detail::DecisionTable>();
          table->family = v.value.family;
          table->target = profile;
          for (auto &[sid, s] : c.strategies)
            if (s.value.family == id && available(sid))
              table->strategies.emplace(sid, s.value);
          for (auto &[rid, r] : c.realizers)
            if (r.value.family == id && available(rid))
              table->realizers.emplace(rid, r.value);
          for (auto &[mid, m] : c.costModels)
            if (m.value.family == id && available(mid)) {
              bool local =
                  field(*c.catalog.getObject(mid), "kind") == "local_estimator";
              (local ? table->localModels : table->models)
                  .emplace(mid, m.value);
            }
          auto selections = mergedField(defaults, overrides, "decisions");
          auto *selection = selections.getObject(id);
          if (pathBindings.count(id)) {
            if (auto *explicitChoices = overrides.getObject("decisions"))
              if (auto *requested = explicitChoices->getObject(id))
                if (requested->getString("realizer") != pathBindings.at(id))
                  return createStringError(
                      name + ": realizer for " + id +
                      " is fixed by the branch attachment");
            if (selection && selection->size() == 1 &&
                selection->getString("realizer") &&
                defaults.getObject("decisions"))
              selections = *defaults.getObject("decisions");
          }
          auto choice = choiceFor(selections, id);
          if (!choice)
            return choice.takeError();
          if (auto privateBinding = pathBindings.find(id);
              privateBinding != pathBindings.end())
            choice->realizer = privateBinding->second;
          if (choice->model.empty() && !table->models.empty()) {
            if (table->models.size() != 1)
              return createStringError(
                  id + ": configuration must choose a cost model");
            choice->model = table->models.begin()->first;
          }
          if (!choice->model.empty())
            chosen.insert(choice->model);
          detail::DecisionProgram program{table, *choice, false};
          if (auto err = program.validate())
            return std::move(err);
          chosen.insert(id);
          chosen.insert(choice->strategies.begin(), choice->strategies.end());
          chosen.insert(choice->realizer);
          stage.groups.push_back(PassGroup::forDecision(program));
          pending.emplace(id, std::move(program));
        }
        for (auto &[id, v] : c.families) {
          if (v.value.materializeAt != at)
            continue;
          if (!pending.count(id))
            return createStringError("materialization precedes decision for " +
                                     id);
          auto program = pending.at(id);
          program.materialize = true;
          stage.groups.push_back(PassGroup::forDecision(std::move(program)));
          pending.erase(id);
        }
        t.stages.push_back(std::move(stage));
      }
      if (!pending.empty())
        return createStringError(name + ": exit before materialization of " +
                                 pending.begin()->first);
      std::vector<RegisterDialects> dialects;
      for (auto &[id, unit] : units)
        if (unit.dialects &&
            owners.count(
                field(*manifest.getObject("units")->getObject(id), "owner")))
          dialects.push_back(unit.dialects);
      t.registerDialects = [dialects](mlir::DialectRegistry &r) {
        for (auto &add : dialects)
          add(r);
      };
      if (!patternCatalog.empty()) {
        mlir::DialectRegistry registry;
        if (front.registerDialects)
          front.registerDialects(registry);
        t.registerDialects(registry);
        for (const auto &entry : *e.getArray("path")) {
          const auto &boundary =
              c.boundaries.at(entry.getAsString()->str())->value;
          if (boundary.dependentDialects)
            boundary.dependentDialects(registry);
        }
        for (const auto &[at, sets] : patternCatalog)
          for (const auto *set : sets)
            if (set->dependentDialects)
              set->dependentDialects(registry);
        mlir::MLIRContext context(registry,
                                  mlir::MLIRContext::Threading::DISABLED);
        context.loadAllAvailableDialects();
        for (const auto &[at, sets] : patternCatalog) {
          mlir::TypeConverter converter;
          converter.addConversion([](mlir::Type type) { return type; });
          for (const auto *set : sets) {
            mlir::RewritePatternSet patterns(&context);
            set->populate(patterns,
                          set->kind == PatternKind::Conversion ? &converter
                                                               : nullptr,
                          *profile);
            auto &meta = *c.catalog.getObject(set->name);
            (*meta.getObject("operations_by_exit"))[name] =
                Array(detail::patternOperations(patterns));
          }
        }
      }
      auto &verify = t.stages.back().verifyOutput;
      verify = [prior = verify, printer = t.printer, profile](mlir::ModuleOp m) {
        if (mlir::failed(prior(m)))
          return mlir::failure();
        return printer.verify(m, *profile);
      };
      (*status)["calibration_profile"] = profile->services.calibrationProfile;
      (*status)["reuse"] = spelling(profile->reuse).str();
      (*status)["numerical"] = profile->numerical.toJSON();

      // Build parity records for all ancestor capabilities on this exit's path.
      std::map<std::string, std::vector<Located<ParityDeclaration>>> byCap;
      if (auto pit = c.parity.find(name); pit != c.parity.end()) {
        for (const auto &entry : pit->second) {
          auto cit = c.capabilities.find(entry.value.capability);
          if (cit == c.capabilities.end() || !available(entry.value.capability))
            return createStringError(
                name + ": parity references unknown or unreachable capability " +
                entry.value.capability);
          for (const auto &b : entry.value.bindings) {
            if (!c.catalog.getObject(b) || !available(b))
              return createStringError(name + ": parity binding " + b +
                                       " is unregistered or unreachable");
          }
          byCap[entry.value.capability].push_back(entry);
        }
      }
      Array parityItems;
      for (const auto &[capId, capLoc] : c.capabilities) {
        if (!available(capId))
          continue;
        auto declIt = byCap.find(capId);
        if (declIt == byCap.end()) {
          parityItems.push_back(Object{
              {"capability", capId},
              {"category", capLoc.value.category},
              {"summary", capLoc.value.summary},
              {"architecture", "*"},
              {"status", "todo"},
              {"registered", false},
              {"selected", false},
              {"auto_generated", true},
              {"bindings", Array{}},
              {"reason", ""},
          });
          continue;
        }
        for (const auto &d : declIt->second) {
          bool isImpl = d.value.status == ParityStatus::Implemented;
          bool anyConfigured = false;
          for (const auto &b : d.value.bindings) {
            if (chosen.count(b)) {
              anyConfigured = true;
              break;
            }
          }
          parityItems.push_back(Object{
              {"capability", capId},
              {"category", capLoc.value.category},
              {"summary", capLoc.value.summary},
              {"architecture", d.value.architecture},
              {"status", spelling(d.value.status).str()},
              {"registered", isImpl},
              {"configured", isImpl && anyConfigured},
              {"selected", false},
              {"auto_generated", false},
              {"bindings", Array(d.value.bindings)},
              {"reason", d.value.reason},
              {"file", d.source.file},
              {"line", d.source.line},
          });
        }
      }
      (*status)["parity"] = std::move(parityItems);

      selected[name] = Array(chosen);
      return t;
    };
    auto made = buildExit();
    (*status)["valid"] = bool(made);
    if (made)
      exits.push_back(std::move(*made));
    else {
      Exit invalid;
      invalid.name = name;
      invalid.error = llvm::toString(made.takeError());
      (*status)["error"] = invalid.error;
      selected[name] = Array{};
      exits.push_back(std::move(invalid));
    }
  }
  description["configuration"] = Object(config);
  for (const auto &[id, set] : c.patterns) {
    auto &meta = *c.catalog.getObject(id);
    std::set<std::string> operations;
    for (const auto &[exit, roots] : *meta.getObject("operations_by_exit"))
      for (const auto &root : *roots.getAsArray())
        operations.insert(root.getAsString()->str());
    meta["operations"] = Array(operations);
  }
  description["components"] = std::move(c.catalog);
  description["selected"] = std::move(selected);
  return Compiler::create(std::move(front), std::move(exits),
                          std::move(description), loadedPluginHandles);
}
