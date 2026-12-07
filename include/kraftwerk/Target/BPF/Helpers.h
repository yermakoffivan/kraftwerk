//===- Helpers.h - Linux eBPF kernel helper IDs and signatures -*- C++ -*-===//
//
// Maps Linux UAPI BPF helper IDs (include/uapi/linux/bpf.h) to their canonical
// names and C signatures for disassembly, lifting, and pseudo-C printing.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_TARGET_BPF_HELPERS_H
#define KRAFTWERK_TARGET_BPF_HELPERS_H

#include "llvm/ADT/StringRef.h"

#include <cstdint>

namespace kraftwerk::bpf {

struct HelperInfo {
  int32_t id;
  const char *name;
  /// Return type kind: 'v' = void, 'p' = void*, 'l' = long/s64, 'u' = u64,
  /// 'i' = int/s32, 'w' = u32.
  char retKind;
  /// Up to 5 parameter kinds (same encoding; '\0' terminates).
  const char *argKinds;
  /// Comma-separated parameter names (matching argKinds).
  const char *argNames;
  bool variadic = false;
};

/// Returns the Linux BPF helper metadata for `id`, or nullptr if unknown.
const HelperInfo *lookupHelper(int32_t id);

/// Returns the helper metadata for a canonical name like "bpf_map_lookup_elem".
const HelperInfo *lookupHelperByName(llvm::StringRef name);

} // namespace kraftwerk::bpf

#endif
