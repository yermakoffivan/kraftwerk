//===- Decoder.h - Standalone RFC 9669 eBPF instruction decoder -*- C++ -*-===//
//
// Decodes eBPF (v1..v4, little- and big-endian) 8-byte and 16-byte (lddw)
// instructions without requiring LLVM's optional BPF MC backend.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_TARGET_BPF_DECODER_H
#define KRAFTWERK_TARGET_BPF_DECODER_H

#include "llvm/ADT/ArrayRef.h"

#include <cstdint>
#include <optional>
#include <string>

namespace kraftwerk::bpf {

// Instruction classes (opcode & 0x07).
enum Class : uint8_t {
  LD = 0x00,
  LDX = 0x01,
  ST = 0x02,
  STX = 0x03,
  ALU = 0x04,
  JMP = 0x05,
  JMP32 = 0x06,
  ALU64 = 0x07,
};

// Source operand modifier (opcode & 0x08).
enum Src : uint8_t {
  K = 0x00, // 32-bit immediate
  X = 0x08, // source register
};

// Memory access sizes (opcode & 0x18).
enum Size : uint8_t {
  W = 0x00,  // 32-bit
  H = 0x08,  // 16-bit
  B = 0x10,  // 8-bit
  DW = 0x18, // 64-bit
};

// Memory access modes (opcode & 0xe0).
enum Mode : uint8_t {
  IMM = 0x00,
  ABS = 0x20,
  IND = 0x40,
  MEM = 0x60,
  MEMSX = 0x80,
  ATOMIC = 0xc0,
};

// ALU / ALU64 ops (opcode & 0xf0).
enum AluOp : uint8_t {
  ADD = 0x00,
  SUB = 0x10,
  MUL = 0x20,
  DIV = 0x30,
  OR = 0x40,
  AND = 0x50,
  LSH = 0x60,
  RSH = 0x70,
  NEG = 0x80,
  MOD = 0x90,
  XOR = 0xa0,
  MOV = 0xb0,
  ARSH = 0xc0,
  END = 0xd0, // ALU: to_le/to_be; ALU64: bswap
};

// JMP / JMP32 ops (opcode & 0xf0).
enum JmpOp : uint8_t {
  JA = 0x00,
  JEQ = 0x10,
  JGT = 0x20,
  JGE = 0x30,
  JSET = 0x40,
  JNE = 0x50,
  JSGT = 0x60,
  JSGE = 0x70,
  CALL = 0x80,
  EXIT = 0x90,
  JLT = 0xa0,
  JLE = 0xb0,
  JSLT = 0xc0,
  JSLE = 0xd0,
};

// Atomic sub-ops encoded in imm (for STX | ATOMIC).
enum AtomicOp : int32_t {
  ATOMIC_ADD = 0x00,
  ATOMIC_OR = 0x40,
  ATOMIC_AND = 0x50,
  ATOMIC_XOR = 0xa0,
  ATOMIC_FETCH = 0x01,
  ATOMIC_XCHG = 0xe1,
  ATOMIC_CMPXCHG = 0xf1,
};

struct DecodedInsn {
  uint8_t opcode = 0;
  uint8_t dst = 0; // 0..10
  uint8_t src = 0; // 0..10 (or pseudo tag for lddw / call)
  int16_t offset = 0;
  int32_t imm = 0;
  uint64_t imm64 = 0; // full 64-bit immediate for lddw (16-byte insn)
  unsigned length = 8;
  bool valid = false;

  uint8_t cls() const { return opcode & 0x07; }
  uint8_t srcKind() const { return opcode & 0x08; }
  uint8_t op() const { return opcode & 0xf0; }
  uint8_t sizeCode() const { return opcode & 0x18; }
  uint8_t mode() const { return opcode & 0xe0; }
  unsigned memBytes() const {
    switch (sizeCode()) {
    case B: return 1;
    case H: return 2;
    case W: return 4;
    case DW: return 8;
    }
    return 0;
  }

  bool isLddw() const { return opcode == (LD | DW | IMM); }
  bool isExit() const { return opcode == (JMP | EXIT); }
  bool isCall() const { return opcode == (JMP | CALL); }
  bool isHelperCall() const { return isCall() && src == 0; }
  bool isSubprogCall() const { return isCall() && src == 1; }
  bool isKfuncCall() const { return isCall() && src == 2; }
  bool isUncondJump() const {
    return opcode == (JMP | JA) || opcode == (JMP32 | JA);
  }
  bool isCondJump() const {
    if (cls() != JMP && cls() != JMP32)
      return false;
    uint8_t o = op();
    return o != JA && o != CALL && o != EXIT;
  }

  /// Direct branch or subprogram call target relative to `addr`.
  std::optional<uint64_t> branchTarget(uint64_t addr) const;
};

/// Decodes one eBPF instruction from `bytes` at `addr`.
DecodedInsn decode(llvm::ArrayRef<uint8_t> bytes, bool bigEndian = false);

/// Formats a decoded instruction in standard eBPF assembly syntax and returns
/// its mnemonic separately via `mnemonicOut` (when non-null).
std::string format(const DecodedInsn &in, uint64_t addr,
                   std::string *mnemonicOut = nullptr);

} // namespace kraftwerk::bpf

#endif
