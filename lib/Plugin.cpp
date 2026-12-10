#include "compilerinfra/Assembly.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/VersionTuple.h"
#include <filesystem>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

using namespace compilerinfra;
using llvm::createStringError;
using llvm::json::Array;
using llvm::json::Object;

llvm::Error Assembly::loadPlugin(llvm::StringRef filename) {
  std::error_code ec;
  auto path = std::filesystem::canonical(filename.str(), ec).string();
  if (ec)
    return createStringError(ec, "loading plugin %s", filename.str().c_str());
  for (const auto &[name, p] : plugins)
    if (p.path == path)
      return llvm::Error::success();

#ifdef _WIN32
  auto lib = LoadLibraryW(std::filesystem::path(path).c_str());
  if (!lib)
    return createStringError("cannot load plugin " + path);
  std::shared_ptr<void> handle(
      lib, [](void *h) { FreeLibrary(static_cast<HMODULE>(h)); });
  auto symbol = GetProcAddress(lib, "ci_plugin_register_v3");
#else
  int flags = RTLD_NOW | RTLD_LOCAL;
#if defined(__linux__) && defined(RTLD_DEEPBIND)
  // -Bsymbolic protects definitions in the product. Undefined references
  // from the plugin must also prefer its DT_NEEDED product to RTLD_GLOBAL.
  flags |= RTLD_DEEPBIND;
#endif
  void *lib = dlopen(path.c_str(), flags);
  if (!lib)
    return createStringError(path + ": " + dlerror());
  std::shared_ptr<void> handle(lib, dlclose);
  auto symbol = dlsym(lib, "ci_plugin_register_v3");
#endif
  if (!symbol)
    return createStringError(
        path + ": expected ci_plugin_register_v3; rebuild with the product SDK");
  Plugin p{{}, nullptr, path};
  PluginContext ctx{
      &p, [](void *out, const PluginDescriptor *desc, PluginBind bind) {
        if (desc) {
          auto &record = *static_cast<Plugin *>(out);
          record.descriptor = *desc;
          record.bind = bind;
        }
      }};
  using Register = const char *(*)(PluginContext &);
  try {
    if (auto *error = reinterpret_cast<Register>(symbol)(ctx))
      return createStringError(path + ": " + error);
  } catch (const std::exception &e) {
    return createStringError(path + ": " + e.what());
  }
  auto name = p.descriptor.name;
  if (!p.bind || name.empty() || !llvm::all_of(name, [](char c) {
        return llvm::isAlnum(c) || c == '-' || c == '_' || c == '.';
      }))
    return createStringError(path + ": invalid native plugin descriptor");
  if (!plugins.emplace(name, std::move(p)).second)
    return createStringError("duplicate plugin " + name);
  loadedPluginHandles.push_back(std::move(handle));
  return llvm::Error::success();
}

namespace {
Object &object(Object &o, llvm::StringRef key) {
  if (!o.get(key))
    o[key.str()] = Object{};
  return *o.getObject(key);
}
std::optional<std::string> primaryUnit(const Object &manifest,
                                       llvm::StringRef owner) {
  bool exit = owner.starts_with("exits/");
  auto *branch = manifest.getObject(exit ? "exits" : "nodes")
                     ->getObject(owner.rsplit('/').second);
  if (branch)
    if (auto id = branch->getString("unit"))
      if (manifest.getObject("units")->getObject(*id)->getString("owner") ==
          owner)
        return id->str();
  return {};
}
} // namespace

llvm::Error Assembly::configurePlugins(Object &manifest, const Object &config) {
  std::set<std::string> disabled;
  if (auto a = config.getArray("disabled_plugins"))
    for (auto &v : *a)
      disabled.insert(v.getAsString()->str());
  auto &unitMap = *manifest.getObject("units");
  auto &product = *manifest.getObject("product");
  Array active;
  for (const auto &[name, p] : plugins) {
    auto id = "plugin/" + name;
    units.erase(id);
    if (!disabled.count(name)) {
      try {
        bind(id, p.bind);
      } catch (const std::exception &e) {
        return createStringError(id + ": " + e.what());
      }
    }
  }
  // Declare new exits before resolving ancestry for other plugins targeting
  // them.
  for (const auto &[name, p] : plugins) {
    const auto &d = p.descriptor;
    auto id = "plugin/" + name;
    if (!units.count(id) || !units.at(id).exit ||
        primaryUnit(manifest, d.owner))
      continue;
    llvm::StringRef owner(d.owner);
    auto exit = owner.consume_front("exits/") ? owner : llvm::StringRef{};
    auto *node = manifest.getObject("nodes")->getObject(
        llvm::StringRef(d.attachAt).split('@').first);
    if (exit.empty() || exit.contains('/') ||
        manifest.getObject("nodes")->get(exit) || !node ||
        !llvm::is_contained(*node->getArray("path"),
                            llvm::json::Value(d.attachAt)) ||
        units.at(id).boundaries.empty())
      return createStringError(
          id + ": new exit needs an attachment boundary and output boundaries");
    Array path, boundaries;
    for (auto &b : *node->getArray("path")) {
      path.push_back(b);
      if (b.getAsString() == d.attachAt)
        break;
    }
    for (auto &b : units.at(id).boundaries) {
      boundaries.push_back(b.value.name);
      path.push_back(exit.str() + "@" + b.value.name);
    }
    (*manifest.getObject("exits"))[exit.str()] =
        Object{{"unit", id},
               {"at", d.attachAt},
               {"name", exit.str()},
               {"description", d.summary},
               {"boundaries", std::move(boundaries)},
               {"path", std::move(path)}};
    unitMap[id] =
        Object{{"owner", d.owner},
               {"allowed", Array(*unitMap.getObject(*node->getString("unit"))
                                      ->getArray("allowed"))}};
  }
  for (const auto &[name, p] : plugins) {
    auto id = "plugin/" + name;
    if (!units.count(id))
      continue;
    const auto &d = p.descriptor;
    auto primary = primaryUnit(manifest, d.owner);
    if (!primary)
      return createStringError(id + ": unknown plugin owner " + d.owner);
    Array allowed(*unitMap.getObject(*primary)->getArray("allowed"));
    for (auto &owner : d.allowedOwners) {
      auto other = primaryUnit(manifest, owner);
      if (!other)
        return createStringError(id + ": unknown allowed owner " + owner);
      if (!llvm::is_contained(allowed, llvm::json::Value(*other)))
        allowed.push_back(*other);
    }
    unitMap[id] = Object{{"owner", d.owner},
                         {"allowed", std::move(allowed)},
                         {"package", "."},
                         {"path", "plugins/" + name},
                         {"directory", "plugins/" + name}};
    auto add = [&](Object &dst, const auto &items) -> llvm::Error {
      for (auto &[key, value] : items) {
        if (dst.get(key))
          return createStringError(id + ": duplicate resource " + key);
        dst[key] = std::decay_t<decltype(value)>(value);
      }
      return llvm::Error::success();
    };
    if (auto err = add(object(manifest, "kernel_sources"), d.kernelSources))
      return err;
    if (!d.calibrations.empty()) {
      llvm::StringRef exit(d.owner);
      if (!exit.consume_front("exits/"))
        return createStringError(id + ": calibration requires an exit owner");
      if (auto err = add(object(object(manifest, "calibrations"), exit),
                         d.calibrations))
        return err;
    }
    for (auto dep : d.optionalDependencies) {
      if (!dep.getString("id") || !dep.getString("version") ||
          !dep.getString("probe"))
        return createStringError(id +
                                 ": dependency needs id, version and probe");
      auto version = *dep.getString("version");
      if (!version.consume_front(">="))
        return createStringError(id +
                                 ": expected dependency version >=min[,<max]");
      auto range = version.split(",<");
      llvm::VersionTuple min, max;
      if (min.tryParse(range.first) ||
          (version.contains(",<") && max.tryParse(range.second)))
        return createStringError(id + ": invalid dependency version " +
                                 version.str());
      if (!dep.get("owner"))
        dep["owner"] = d.owner;
      auto owner = dep.getString("owner");
      if (!owner || !owner->starts_with("exits/") ||
          !primaryUnit(manifest, *owner))
        return createStringError(id + ": dependency requires an exit owner");
      if (!product.get("optional_dependencies"))
        product["optional_dependencies"] = Array{};
      auto &deps = *product.getArray("optional_dependencies");
      if (llvm::any_of(deps, [&](auto &v) {
            return v.getAsObject()->getString("id") == dep.getString("id");
          }))
        return createStringError(id + ": duplicate dependency " +
                                 dep.getString("id")->str());
      deps.push_back(std::move(dep));
    }
    active.push_back(Object{{"name", name},
                            {"owner", d.owner},
                            {"version", d.version},
                            {"summary", d.summary},
                            {"unit", id},
                            {"path", p.path}});
  }
  manifest["plugins"] = std::move(active);
  return llvm::Error::success();
}
