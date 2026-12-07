#pragma once

#include "compilerinfra/Assembly.h"

namespace compilerinfra::detail {

struct BoundaryPatterns {
  std::string at;
  DialectGate gate;
  std::vector<PatternContribution> enabled;
  std::shared_ptr<const TargetProfile> profile;

  bool converts() const;
  bool empty() const { return enabled.empty() && !converts(); }
  void build(mlir::OpPassManager &, const PatternObserver &) const;
  mlir::LogicalResult verify(mlir::ModuleOp) const;
};

} // namespace compilerinfra::detail
