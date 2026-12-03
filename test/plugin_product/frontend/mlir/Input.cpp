#include "compilerinfra/Assembly.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"

namespace CI_UNIT_NAMESPACE {
void bind(compilerinfra::Unit &unit) {
  unit.dialects = [](mlir::DialectRegistry &r) {
    r.insert<mlir::arith::ArithDialect, mlir::func::FuncDialect>();
  };
}
} // namespace CI_UNIT_NAMESPACE
