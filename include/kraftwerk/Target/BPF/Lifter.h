//===- Lifter.h - eBPF (RFC 9669) front end --------------------*- C++ -*-===//
//
// State: Target/Common/ArchState.cpp (Arch::BPF): r0-r10 (64-bit; r10 is the
// read-only frame pointer), memory. No hardware status flags.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_TARGET_BPF_LIFTER_H
#define KRAFTWERK_TARGET_BPF_LIFTER_H

#include "kraftwerk/Support/BinaryImage.h"
#include "kraftwerk/Target/Common/Lifter.h"

#include <cstdint>
#include <memory>

namespace kraftwerk::bpf {

using common::LiftOptions;

constexpr unsigned kNumGPRs = 11;
constexpr unsigned kSp = 10;
constexpr unsigned kMem = 11;

/// Synthetic call target address ranges for eBPF kernel helpers and kfuncs:
///   helper id N  -> kHelperCallBase + N
///   kfunc at VA  -> kKfuncCallBase | (siteAddr & 0x0fffffff)
constexpr uint64_t kHelperCallBase = 0xffff'ffff'f000'0000ULL;
constexpr uint64_t kKfuncCallBase = 0xffff'ffff'e000'0000ULL;
constexpr uint64_t kSyntheticMask = 0xffff'ffff'f000'0000ULL;

inline bool isHelperTarget(uint64_t target) {
  return (target & kSyntheticMask) == kHelperCallBase;
}
inline int32_t helperIdFromTarget(uint64_t target) {
  return int32_t(target & 0x0fff'ffffULL);
}
inline bool isKfuncTarget(uint64_t target) {
  return (target & kSyntheticMask) == kKfuncCallBase;
}

/// The state wrapper's memory layout (`@name.state(ptr)`, difftest):
/// r0-r10 as 8-byte fields.
struct StateLayout {
  static constexpr unsigned r(unsigned i) { return 8 * i; }
  static constexpr unsigned size = 8 * kNumGPRs;
};

std::unique_ptr<common::FrontEnd> createFrontEnd(const BinaryImage &image);

mlir::FailureOr<mlir::func::FuncOp>
liftFunction(mlir::ModuleOp module, const BinaryImage &image, uint64_t entry,
             llvm::StringRef name, const LiftOptions &options = {});

} // namespace kraftwerk::bpf

#endif
