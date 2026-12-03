#include "compilerinfra/Assembly.h"
#include "compilerinfra/Runtime.h"
#include "mlir/IR/Verifier.h"

namespace CI_UNIT_NAMESPACE {
using namespace compilerinfra;
void bind(Unit &u) {
  u.boundaries.push_back({{"ready",
                           [](mlir::OpPassManager &, const TargetProfile &) {
                             return llvm::Error::success();
                           },
                           [](mlir::ModuleOp m, const TargetProfile &) {
                             return mlir::verify(m);
                           }},
                          COMPILERINFRA_SOURCE});
  ExitImplementation exit;
  exit.terminal.operations["builtin.module"] =
      PrintRule::regionFormat("module {", "", "", "}", false);
  exit.terminal.operations["arith.constant"] =
      PrintRule::format("$r0 = {value}");
  exit.terminal.operations["arith.addi"] =
      PrintRule::format("$r0 = $symbol($0,$1)");
  exit.terminal.package = [](mlir::DictionaryAttr, const auto &files,
                             llvm::raw_pwrite_stream &out) -> llvm::Error {
    if (ci_abi_version() != 1)
      return llvm::createStringError("product ABI symbol was interposed");
    out << files.at("");
    return llvm::Error::success();
  };
  u.exit = Located<ExitImplementation>{std::move(exit), COMPILERINFRA_SOURCE};
}
} // namespace CI_UNIT_NAMESPACE
