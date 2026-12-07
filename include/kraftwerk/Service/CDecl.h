//===- CDecl.h - C declarations to type library entries ---------*- C++ -*-===//
//
// A small parser for the C declarations a user writes while reversing:
// struct / union / enum definitions, typedefs, function prototypes and
// `#define NAME <integer expression>`, with `#pragma pack`, bit-fields,
// arrays, function pointers and `sizeof`. Types resolve against a type
// library (the platform's, or a project's user overlay); layouts follow
// the usual C rules with the library's sizes. The result is type library
// lines (format v2, docs/types-design.md) for TypeLibrary::overlay.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_SERVICE_CDECL_H
#define KRAFTWERK_SERVICE_CDECL_H

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/JSON.h"

#include <optional>
#include <string>
#include <vector>

namespace kraftwerk::service {

class TypeLibrary;

struct CDeclError {
  unsigned line = 0; // 1-based
  std::string message;
};

struct CDeclResult {
  /// Type library lines (without a header), one per declared name, plus
  /// builtin and <stdint.h> types the library lacks.
  std::string entries;
  /// What the text declares, in order ("struct node", "node_t", "check").
  std::vector<std::string> declared;
  std::vector<CDeclError> errors;
};

/// Parses declarations against `lib`. A declaration with an error is
/// skipped (up to its `;`); the others are kept.
CDeclResult parseCDeclarations(llvm::StringRef text, const TypeLibrary &lib);

/// One function declaration ("int check(const char *key, unsigned n)", the
/// `;` optional) as a library function entry without "kind": "name",
/// "params" [{"name", "type"}], "ret", "variadic". `extra` gets library
/// lines for builtin types `lib` lacks.
std::optional<llvm::json::Object> parseCFunction(llvm::StringRef text, const TypeLibrary &lib,
                                                 std::string &error, std::string *extra = nullptr);

/// A type name ("struct node *", "DWORD[4]", "int (*)(void *)") as a type
/// expression.
std::optional<llvm::json::Value> parseCTypeName(llvm::StringRef text, const TypeLibrary &lib,
                                                std::string &error, std::string *extra = nullptr);

/// A library line: {"kind":K,"name":N, ...rest}, keys in the order the
/// loader needs.
std::string libraryLine(llvm::StringRef kind, llvm::StringRef name, const llvm::json::Object &rest);

} // namespace kraftwerk::service

#endif
