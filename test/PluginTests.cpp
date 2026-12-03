#include "compilerinfra/Runtime.h"
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
using Handle = std::unique_ptr<ci_compiler, decltype(&ci_close)>;
std::string take(const char *error) {
  std::string message = error ? error : "";
  ci_free(error);
  return message;
}
void check(const char *error) {
  if (error)
    throw std::runtime_error(take(error));
}
void require(bool ok, const std::string &message) {
  if (!ok)
    throw std::runtime_error(message);
}
void contains(const std::string &s, const std::string &part) {
  require(s.find(part) != std::string::npos, "missing " + part + " in " + s);
}
struct Buffer : ci_buffer {
  Buffer() : ci_buffer{nullptr, 0} {}
  ~Buffer() { ci_free(data); }
  std::string str() const {
    return size ? std::string(static_cast<const char *>(data), size) : "";
  }
};
Handle open(const std::string &config) {
  ci_compiler *handle = nullptr;
  check(ci_open(config.c_str(), &handle));
  return Handle(handle, ci_close);
}
Handle derive(const Handle &parent, const std::string &config) {
  ci_compiler *child = nullptr;
  check(ci_derive(parent.get(), config.c_str(), &child));
  return Handle(child, ci_close);
}
std::string compile(const Handle &handle, const std::string &ir,
                    const char *through) {
  Buffer out;
  check(ci_compile(handle.get(), "text", ir.data(), ir.size(), nullptr, through,
                   1, &out, nullptr));
  return out.str();
}
void verify(const std::string &path) {
  const std::string config = "{\"plugins\":[\"" + path + "\"]}";
  const std::string source = "module { %c = arith.constant 5 : i32 }";
  auto base = open("{}");
  auto child = derive(base, config);
  const auto original = compile(base, source, "text@ready");
  base.reset(); // Child must retain its assembly and plugin functions.
  auto loaded = open(config);
  Buffer description;
  check(ci_describe(child.get(), &description));
  contains(description.str(), "plugin/sample::add-cost");
  contains(description.str(), "plugin/sample::double");
  contains(description.str(), "dialect_gate");
  contains(compile(child, source, nullptr), "sample_add");
  require(compile(loaded, source, nullptr) == compile(child, source, nullptr),
          "opening and deriving with a plugin produced different artifacts");

  auto off = derive(
      child,
      R"({"exits":{"text":{"optimizations":{"plugin/sample::double":false}}}})");
  auto disabled = derive(child, R"({"disabled_plugins":["sample"]})");
  require(compile(off, source, "text@ready") == original,
          "disabled contribution changed IR");
  require(compile(disabled, source, "text@ready") == original,
          "disabled plugin changed IR");
  auto reopened = derive(disabled, R"({"disabled_plugins":[]})");
  contains(compile(reopened, source, nullptr), "sample_add");
  Buffer package, report;
  check(ci_compile_measured(child.get(), "text", source.data(), source.size(),
                            &package, &report));
  contains(report.str(), "sample-v1");
  for (auto ir : {std::string("module { %v = arith.constant 3 : i32 %w = "
                              "arith.subi %v, %v : i32 }"),
                  std::string("module { func.func private @forbidden() }"),
                  std::string("module { %v = arith.constant 3 : i32 "
                              "%w = builtin.unrealized_conversion_cast %v : "
                              "i32 to i64 }")}) {
    Buffer out;
    auto message = take(ci_compile(child.get(), "text", ir.data(), ir.size(),
                                   nullptr, "math@imported", 1, &out, nullptr));
    contains(message, "forbidden at boundary 'math@imported' by dialect gate");
  }
  // Resume from the actual emitted boundary rather than reparsing author
  // source.
  auto edited = compile(child, source, "math@selected");
  auto pos = edited.find("constant 5");
  require(pos != std::string::npos, "checkpoint lost its constant");
  edited.replace(pos, 10, "constant 7");
  Buffer result, trace;
  check(ci_compile_replay(child.get(), "text", "math@selected", edited.data(),
                          edited.size(), nullptr, &result, &trace));
  require(result.str().rfind("CIMEAS1\n", 0) == 0,
          "missing measured artifact envelope");
  contains(trace.str(), "math@selected");
  contains(result.str(), "sample_add");
}
} // namespace

int main(int argc, char **argv) {
  try {
    require(argc == 2, "expected plugin path");
    verify(argv[1]);
    return EXIT_SUCCESS;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return EXIT_FAILURE;
  }
}
