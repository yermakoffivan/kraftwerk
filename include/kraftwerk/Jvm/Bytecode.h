//===- Bytecode.h - Complete JVMS bytecode decoder & disassembler *- C++ -*-===//

#ifndef KRAFTWERK_JVM_BYTECODE_H
#define KRAFTWERK_JVM_BYTECODE_H

#include "kraftwerk/Jvm/ClassFile.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <cstdint>
#include <string>
#include <vector>

namespace kraftwerk::jvm {

struct SwitchCase {
  int32_t match = 0;
  int32_t targetPc = 0;
};

struct JvmInsn {
  uint32_t pc = 0;
  uint32_t size = 0;
  uint8_t opcode = 0;
  bool isWide = false;
  int32_t imm = 0;  // local slot / constant / cp index / branch target PC / atype / default PC
  int32_t imm2 = 0; // iinc delta / invokeinterface count / multianewarray dims / tableswitch low
  int32_t imm3 = 0; // tableswitch high
  std::vector<SwitchCase> switchCases; // tableswitch / lookupswitch
};

/// Canonical JVMS mnemonic for opcode 0x00..0xC9.
llvm::StringRef opcodeName(uint8_t opcode);

/// Decodes a method's bytecode array into a linear instruction sequence.
llvm::Expected<std::vector<JvmInsn>> decodeBytecode(llvm::ArrayRef<uint8_t> code);

/// Prints a `javap -c`-style disassembly of one method (signature, bytecode
/// with constant-pool comments, exception table, and bootstrap annotations).
std::string printMethodBytecode(const ClassFile &cls, const MethodInfo &m);

/// Prints a `javap`-style listing of an entire class.
std::string printClassBytecode(const ClassFile &cls);

} // namespace kraftwerk::jvm

#endif
