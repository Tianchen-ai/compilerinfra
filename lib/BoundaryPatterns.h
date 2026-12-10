#pragma once

#include "compilerinfra/Assembly.h"

namespace compilerinfra::detail {

llvm::json::Array declaredDialectNames(const RegisterDialects &);
std::set<std::string> patternOperations(mlir::RewritePatternSet &);

struct BoundaryPatterns {
  std::string at;
  DialectGate gate;
  std::vector<PatternContribution> enabled;
  std::shared_ptr<const TargetProfile> profile;
  RegisterDialects dependentDialects;

  bool converts() const;
  bool empty() const {
    return enabled.empty() && !dependentDialects && !converts();
  }
  void build(mlir::OpPassManager &, const PatternObserver &) const;
  mlir::LogicalResult verify(mlir::ModuleOp) const;
};

} // namespace compilerinfra::detail
