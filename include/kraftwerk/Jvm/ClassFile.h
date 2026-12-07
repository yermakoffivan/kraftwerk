//===- ClassFile.h - Hardened JVM .class file parser -------------*- C++ -*-===//
//
// Parses Java class files (JVMS Java 1..25, major versions 45..70) into a
// clean, bounds-checked in-memory representation: constant pool (all 17 tags),
// class metadata, fields, methods, Code attributes, exception tables,
// BootstrapMethods, LineNumberTable, LocalVariableTable, MethodParameters, and
// Record/InnerClasses attributes.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_JVM_CLASSFILE_H
#define KRAFTWERK_JVM_CLASSFILE_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kraftwerk::jvm {

namespace acc {
constexpr uint16_t Public = 0x0001;
constexpr uint16_t Private = 0x0002;
constexpr uint16_t Protected = 0x0004;
constexpr uint16_t Static = 0x0008;
constexpr uint16_t Final = 0x0010;
constexpr uint16_t Super = 0x0020;
constexpr uint16_t Synchronized = 0x0020;
constexpr uint16_t Bridge = 0x0040;
constexpr uint16_t Volatile = 0x0040;
constexpr uint16_t Transient = 0x0080;
constexpr uint16_t Varargs = 0x0080;
constexpr uint16_t Native = 0x0100;
constexpr uint16_t Interface = 0x0200;
constexpr uint16_t Abstract = 0x0400;
constexpr uint16_t Strict = 0x0800;
constexpr uint16_t Synthetic = 0x1000;
constexpr uint16_t Annotation = 0x2000;
constexpr uint16_t Enum = 0x4000;
constexpr uint16_t Module = 0x8000;
} // namespace acc

enum class CpTag : uint8_t {
  Empty = 0,
  Utf8 = 1,
  Integer = 3,
  Float = 4,
  Long = 5,
  Double = 6,
  Class = 7,
  String = 8,
  Fieldref = 9,
  Methodref = 10,
  InterfaceMethodref = 11,
  NameAndType = 12,
  MethodHandle = 15,
  MethodType = 16,
  Dynamic = 17,
  InvokeDynamic = 18,
  Module = 19,
  Package = 20,
};

struct CpEntry {
  CpTag tag = CpTag::Empty;
  std::string utf8;   // Utf8
  uint64_t bits = 0;  // Integer (low 32), Float (low 32), Long, Double
  uint16_t idx1 = 0;  // Class/String/MethodType/Module/Package: name/desc idx;
                      // *ref: classIdx; NameAndType: nameIdx;
                      // Dynamic/InvokeDynamic: bsmIdx; MethodHandle: refIdx
  uint16_t idx2 = 0;  // *ref: natIdx; NameAndType: descIdx; Dynamic/InvokeDynamic: natIdx
  uint8_t refKind = 0; // MethodHandle: 1..9
};

struct BootstrapMethod {
  uint16_t methodHandleIdx = 0;
  std::vector<uint16_t> args;
};

struct ExceptionHandler {
  uint16_t startPc = 0;
  uint16_t endPc = 0;
  uint16_t handlerPc = 0;
  uint16_t catchTypeIdx = 0; // 0 = catch-all (finally)
  std::string catchType;     // internal name ("java/lang/Exception"), "" for catch-all
};

struct LineNumberEntry {
  uint16_t startPc = 0;
  uint16_t lineNumber = 0;
};

struct LocalVarEntry {
  uint16_t startPc = 0;
  uint16_t length = 0;
  uint16_t slot = 0;
  std::string name;
  std::string descriptor;
};

struct CodeAttr {
  uint16_t maxStack = 0;
  uint16_t maxLocals = 0;
  std::vector<uint8_t> code;
  std::vector<ExceptionHandler> exceptions;
  std::vector<LineNumberEntry> lineNumbers;
  std::vector<LocalVarEntry> localVars;
};

struct FieldInfo {
  uint16_t access = 0;
  std::string name;
  std::string descriptor;
  std::string signature;
  uint16_t constValueIdx = 0; // ConstantValue CP index (0 if none)
};

struct MethodInfo {
  uint16_t access = 0;
  std::string name;
  std::string descriptor;
  std::string signature;
  std::vector<std::string> paramNames; // from MethodParameters if present
  std::optional<CodeAttr> code;
};

struct ClassFile {
  uint16_t minorVersion = 0;
  uint16_t majorVersion = 0;
  uint16_t access = 0;
  std::string thisClass;  // internal name: "com/example/Foo"
  std::string superClass; // "" for java/lang/Object
  std::vector<std::string> interfaces;
  std::string sourceFile;
  std::string signature;
  std::vector<CpEntry> cp; // 1-indexed (cp[0] is Empty)
  std::vector<FieldInfo> fields;
  std::vector<MethodInfo> methods;
  std::vector<BootstrapMethod> bootstrapMethods;

  /// Returns "Lcom/example/Foo;" (JVM/DEX class descriptor).
  std::string descriptor() const { return "L" + thisClass + ";"; }

  /// True for a valid Java `.class` header (disambiguates 0xCAFEBABE from
  /// Mach-O universal binaries, where bytes 6..7 hold nfat_arch < 45).
  static bool hasClassMagic(llvm::ArrayRef<uint8_t> bytes);

  /// Parses a `.class` binary buffer.
  static llvm::Expected<std::unique_ptr<ClassFile>> parse(llvm::ArrayRef<uint8_t> bytes);

  // Constant-pool helpers (bounds-checked, return empty on bad index).
  const CpEntry *cpAt(uint16_t idx) const {
    return idx > 0 && idx < cp.size() ? &cp[idx] : nullptr;
  }
  std::string cpUtf8(uint16_t idx) const;
  std::string cpClass(uint16_t idx) const; // internal name ("java/lang/Object" or "[I")
  std::string cpClassDescriptor(uint16_t idx) const; // "Ljava/lang/Object;" or "[I"
  std::string cpString(uint16_t idx) const;
  bool cpNameAndType(uint16_t idx, std::string &name, std::string &desc) const;
  /// Resolves Fieldref / Methodref / InterfaceMethodref into owner, name, desc.
  bool cpMemberRef(uint16_t idx, std::string &owner, std::string &name, std::string &desc) const;
  /// Formats a MethodHandle CP entry in Kraftwerk's JIR bootstrap spelling
  /// ("invoke-static La/B;->m(...)R", "invoke-constructor ...", etc.).
  std::string formatMethodHandle(uint16_t idx) const;
};

/// Converts an internal class name ("java/lang/String" or "[I") to a type
/// descriptor ("Ljava/lang/String;" or "[I").
inline std::string internalToDescriptor(llvm::StringRef internal) {
  if (internal.empty())
    return "";
  if (internal.front() == '[' || (internal.front() == 'L' && internal.back() == ';'))
    return internal.str();
  return ("L" + internal + ";").str();
}

} // namespace kraftwerk::jvm

#endif
