#pragma once
#include "llvm/Support/JSON.h"
#include <map>
#include <string>
#include <vector>

namespace compilerinfra {
class Unit;
struct PluginDescriptor {
  std::string name, owner, version = "0.1.0", summary;
  std::vector<std::string> allowedOwners;
  std::map<std::string, std::string> kernelSources;
  std::map<std::string, llvm::json::Object> calibrations;
  std::vector<llvm::json::Object> optionalDependencies;
  // Parent boundary when introducing a new exit.
  std::string attachAt;
};
using PluginBind = void (*)(Unit &);
struct PluginContext {
  void *userData;
  void (*add)(void *, const PluginDescriptor *, PluginBind);
};
} // namespace compilerinfra

#if defined(_WIN32)
#define CI_PLUGIN_EXPORT __declspec(dllexport)
#else
#define CI_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

// Version 3 reflects the PatternContribution layout without a root list.
// The binding must use the same product SDK, LLVM and C++ ABI as the host.
#define COMPILERINFRA_PLUGIN(DescribeFn, BindFn)                               \
  extern "C" CI_PLUGIN_EXPORT const char *ci_plugin_register_v3(               \
      ::compilerinfra::PluginContext &context) {                               \
    auto descriptor = DescribeFn();                                            \
    context.add(context.userData, &descriptor, BindFn);                        \
    return nullptr;                                                            \
  }
