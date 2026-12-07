//===- BTF.h - Linux BTF (.BTF section) parser -----------------*- C++ -*-===//
//
// Parses the compact BTF type graph embedded in eBPF ELF objects (clang -g)
// to recover function prototypes, parameter names/types, and struct layouts.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_TARGET_BPF_BTF_H
#define KRAFTWERK_TARGET_BPF_BTF_H

#include "llvm/ADT/ArrayRef.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace kraftwerk::bpf {

struct BtfField {
  std::string name;
  std::string typeName;
  unsigned byteSize = 0;
  unsigned bitOffset = 0;
  bool isPointer = false;
  bool isSigned = false;
};

struct BtfStruct {
  std::string name;
  unsigned size = 0;
  bool isUnion = false;
  std::vector<BtfField> fields;
};

struct BtfParam {
  std::string name;
  std::string typeName;
  unsigned byteSize = 8;
  bool isPointer = false;
  bool isSigned = false;
  bool isVoid = false;
};

struct BtfFunc {
  std::string name;
  BtfParam ret;
  std::vector<BtfParam> params;
};

struct BtfInfo {
  bool valid = false;
  std::map<std::string, BtfFunc> funcs;
  std::map<std::string, BtfStruct> structs;
};

/// Parses a `.BTF` section payload (magic 0xeb9f, either endianness).
BtfInfo parseBTF(llvm::ArrayRef<uint8_t> data);

} // namespace kraftwerk::bpf

#endif
