//===- CDecl.cpp - C declarations to type library entries -----------------===//
//
// See CDecl.h. A recursive-descent parser over a token list: declaration
// specifiers, then declarators (pointers, a parenthesized inner declarator,
// array and function suffixes), applied inside out. Every finished entry is
// added to an overlay of the library at once, so later declarations (and
// layouts) see it.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Service/CDecl.h"
#include "kraftwerk/Service/TypeLibrary.h"

#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/raw_ostream.h"

#include <map>
#include <memory>
#include <set>

using namespace kraftwerk::service;
namespace json = llvm::json;

std::string kraftwerk::service::libraryLine(llvm::StringRef kind, llvm::StringRef name,
                                            const json::Object &rest) {
  std::string body;
  llvm::raw_string_ostream os(body);
  os << json::Value(json::Object(rest));
  os.flush();
  std::string n;
  llvm::raw_string_ostream ns(n);
  ns << json::Value(name.str());
  ns.flush();
  std::string out = "{\"kind\":\"" + kind.str() + "\",\"name\":" + n;
  if (body.size() > 2)
    out += "," + body.substr(1);
  else
    out += "}";
  return out;
}

namespace {

struct Tok {
  enum Kind { Ident, Num, Punct, Directive, End } k = End;
  std::string s;
  uint64_t v = 0;
  unsigned line = 0;
};

std::vector<Tok> lex(llvm::StringRef text, std::string &error, unsigned &errorLine) {
  std::vector<Tok> out;
  unsigned line = 1;
  bool lineStart = true;
  size_t i = 0, n = text.size();
  while (i < n) {
    char c = text[i];
    if (c == '\n') {
      ++line;
      lineStart = true;
      ++i;
      continue;
    }
    if (isspace(uint8_t(c))) {
      ++i;
      continue;
    }
    if (text.substr(i).starts_with("//")) {
      while (i < n && text[i] != '\n')
        ++i;
      continue;
    }
    if (text.substr(i).starts_with("/*")) {
      size_t e = text.find("*/", i + 2);
      e = e == llvm::StringRef::npos ? n : e + 2;
      line += text.slice(i, e).count('\n');
      i = e;
      continue;
    }
    if (c == '#' && lineStart) {
      // The directive with its continuation lines.
      Tok t{Tok::Directive, "", 0, line};
      ++i;
      while (i < n && text[i] != '\n') {
        if (text[i] == '\\' && i + 1 < n && text[i + 1] == '\n') {
          ++line;
          i += 2;
          t.s += ' ';
          continue;
        }
        if (text.substr(i).starts_with("//"))
          break;
        t.s += text[i++];
      }
      while (i < n && text[i] != '\n')
        ++i;
      out.push_back(t);
      continue;
    }
    lineStart = false;
    if (isalpha(uint8_t(c)) || c == '_') {
      size_t s = i;
      while (i < n && (isalnum(uint8_t(text[i])) || text[i] == '_'))
        ++i;
      out.push_back({Tok::Ident, text.slice(s, i).str(), 0, line});
      continue;
    }
    if (isdigit(uint8_t(c))) {
      size_t s = i;
      while (i < n && (isalnum(uint8_t(text[i])) || text[i] == '.'))
        ++i;
      llvm::StringRef num = text.slice(s, i);
      while (!num.empty() && (num.back() == 'u' || num.back() == 'U' || num.back() == 'l' ||
                              num.back() == 'L'))
        num = num.drop_back();
      uint64_t v = 0;
      if (num.getAsInteger(0, v)) {
        error = "bad number '" + text.slice(s, i).str() + "'";
        errorLine = line;
        return {};
      }
      out.push_back({Tok::Num, text.slice(s, i).str(), v, line});
      continue;
    }
    if (c == '\'') {
      // 'a', '\n', '\0', '\x41'.
      size_t e = i + 1;
      uint64_t v = 0;
      if (e < n && text[e] == '\\' && e + 1 < n) {
        char x = text[e + 1];
        e += 2;
        if (x == 'x') {
          size_t s = e;
          while (e < n && isxdigit(uint8_t(text[e])))
            ++e;
          text.slice(s, e).getAsInteger(16, v);
        } else if (isdigit(uint8_t(x))) {
          size_t s = e - 1;
          while (e < n && isdigit(uint8_t(text[e])))
            ++e;
          text.slice(s, e).getAsInteger(8, v);
        } else {
          v = x == 'n' ? 10 : x == 't' ? 9 : x == 'r' ? 13 : x == '0' ? 0 : uint8_t(x);
        }
      } else if (e < n) {
        v = uint8_t(text[e++]);
      }
      if (e >= n || text[e] != '\'') {
        error = "bad character constant";
        errorLine = line;
        return {};
      }
      out.push_back({Tok::Num, text.slice(i, e + 1).str(), v, line});
      i = e + 1;
      continue;
    }
    for (const char *p : {"...", "<<", ">>", "::"})
      if (text.substr(i).starts_with(p)) {
        out.push_back({Tok::Punct, p, 0, line});
        i += strlen(p);
        goto next;
      }
    if (llvm::StringRef("{}()[];,*=:&|^~!+-/%<>?.").contains(c)) {
      out.push_back({Tok::Punct, std::string(1, c), 0, line});
      ++i;
      continue;
    }
    error = std::string("unexpected character '") + c + "'";
    errorLine = line;
    return {};
  next:;
  }
  out.push_back({Tok::End, "", 0, line});
  return out;
}

// Words that carry no type information here: storage classes, qualifiers
// other than const, calling conventions and the usual Windows macros.
bool ignorable(llvm::StringRef w) {
  return llvm::StringSwitch<bool>(w)
      .Cases({"extern", "static", "inline", "__inline", "__forceinline", "register", "volatile",
              "restrict", "__restrict", "__unaligned", "__ptr32", "__ptr64", "near", "far",
              "NEAR", "FAR"}, true)
      .Cases({"WINAPI", "APIENTRY", "CALLBACK", "NTAPI", "WINAPIV", "STDAPI", "__stdcall",
              "__cdecl", "__fastcall", "__thiscall", "__vectorcall", "_stdcall", "_cdecl",
              "_fastcall", "__clrcall", "IN", "OUT", "OPTIONAL", "CONST"}, true)
      .Default(false);
}

bool callingConvention(llvm::StringRef w) {
  return llvm::StringSwitch<bool>(w)
      .Cases({"WINAPI", "APIENTRY", "CALLBACK", "NTAPI", "WINAPIV", "__stdcall", "__cdecl",
              "__fastcall", "__thiscall", "__vectorcall", "_stdcall", "_cdecl", "_fastcall"},
             true)
      .Default(false);
}

// SAL annotations (_In_, _Out_writes_(n), _Inout_opt_, ...).
bool sal(llvm::StringRef w) {
  return w.starts_with("_In") || w.starts_with("_Out") || w.starts_with("_Ret") ||
         w.starts_with("_Pre") || w.starts_with("_Post") || w == "_Reserved_" ||
         w.starts_with("_Frees") || w.starts_with("_Field") || w.starts_with("_Deref") ||
         w == "_Success_" || w == "_Check_return_" || w == "_Must_inspect_result_";
}

class Parser {
public:
  Parser(const TypeLibrary &base) : base(base) {}

  CDeclResult run(llvm::StringRef text) {
    CDeclResult r;
    std::string err;
    unsigned errLine = 0;
    toks = lex(text, err, errLine);
    if (!err.empty()) {
      r.errors.push_back({errLine, err});
      return r;
    }
    while (!at(Tok::End)) {
      size_t start = p;
      error.clear();
      if (!top()) {
        r.errors.push_back({errorLine ? errorLine : toks[start].line, error});
        recover(start);
      }
    }
    r.entries = entries();
    r.declared = declared;
    return r;
  }

  std::optional<json::Object> function(llvm::StringRef text, std::string &err) {
    if (!load(text, err))
      return std::nullopt;
    bool isTypedef = false;
    auto t = specifiers(isTypedef);
    std::string name;
    std::optional<json::Value> d;
    if (t)
      d = declarator(*t, name, false);
    if (d && is(";"))
      ++p;
    if (d && !at(Tok::End))
      fail("unexpected '" + cur().s + "' after the declaration");
    if (!d || !error.empty()) {
      err = error;
      return std::nullopt;
    }
    const json::Object *o = d->getAsObject();
    if (!o || !o->getObject("fn") || name.empty()) {
      err = "not a function declaration";
      return std::nullopt;
    }
    return funcEntry(name, *o->getObject("fn"));
  }

  std::optional<json::Value> typeName(llvm::StringRef text, std::string &err) {
    if (!load(text, err))
      return std::nullopt;
    bool isTypedef = false;
    auto t = specifiers(isTypedef);
    std::string name;
    std::optional<json::Value> d;
    if (t)
      d = declarator(*t, name, true);
    if (d && !at(Tok::End))
      fail("unexpected '" + cur().s + "' after the type");
    if (!d || !error.empty()) {
      err = error;
      return std::nullopt;
    }
    return d;
  }

  std::string entries() const {
    std::string s;
    for (const auto &[k, line] : lines)
      s += line + "\n";
    return s;
  }

private:
  const TypeLibrary &base;
  std::unique_ptr<TypeLibrary> overlay; // base + lines
  std::vector<Tok> toks;
  size_t p = 0;
  std::map<std::pair<std::string, std::string>, std::string> lines; // (kind, name) -> line
  std::vector<std::string> declared;
  std::map<std::string, int64_t> constants;
  std::string error;
  unsigned errorLine = 0;
  unsigned pack = 0; // #pragma pack (0: natural)
  std::vector<unsigned> packStack;
  // The parameter names of the function suffix applied last (the one next
  // to the declared name).
  std::vector<std::string> lastParamNames;

  bool load(llvm::StringRef text, std::string &err) {
    unsigned line = 0;
    toks = lex(text, err, line);
    p = 0;
    return err.empty();
  }

  const TypeLibrary &lib() const { return overlay ? *overlay : base; }
  const Tok &cur() const { return toks[std::min(p, toks.size() - 1)]; }
  const Tok &peek(size_t k = 1) const { return toks[std::min(p + k, toks.size() - 1)]; }
  bool at(Tok::Kind k) const { return cur().k == k; }
  bool is(llvm::StringRef s) const { return cur().k == Tok::Punct && cur().s == s; }
  bool isWord(llvm::StringRef s) const { return cur().k == Tok::Ident && cur().s == s; }

  bool fail(const std::string &msg) {
    if (error.empty()) {
      error = msg;
      errorLine = cur().line;
    }
    return false;
  }
  bool expect(llvm::StringRef s) {
    if (!is(s))
      return fail("expected '" + s.str() + "'" +
                  (at(Tok::End) ? " at the end" : ", found '" + cur().s + "'"));
    ++p;
    return true;
  }

  // Skips the rest of a failed declaration: past its ';' at brace depth 0
  // (or past a closing '}' that ends a definition).
  void recover(size_t start) {
    if (p <= start)
      p = start;
    int depth = 0;
    for (size_t i = start; i < p && i < toks.size(); ++i)
      depth += toks[i].s == "{" ? 1 : toks[i].s == "}" ? -1 : 0;
    while (!at(Tok::End)) {
      if (at(Tok::Directive) && depth == 0)
        return;
      if (is("{"))
        ++depth;
      if (is("}"))
        --depth;
      if (is(";") && depth <= 0) {
        ++p;
        return;
      }
      ++p;
    }
  }

  void add(llvm::StringRef kind, llvm::StringRef name, const json::Object &rest,
           bool isDeclared = true) {
    lines[{kind.str(), name.str()}] = libraryLine(kind, name, rest);
    if (isDeclared) {
      std::string d = (kind == "const" ? "#define " : "") + name.str();
      if (std::find(declared.begin(), declared.end(), d) == declared.end())
        declared.push_back(d);
    }
    overlay = TypeLibrary::overlay(entries(), base, "user-parse");
  }

  // A builtin the library lacks (names as clang spells them).
  void ensureBuiltin(const std::string &name) {
    if (lib().definition(name))
      return;
    bool win = lib().platform() == "windows";
    unsigned ptr = lib().pointerSize();
    unsigned size = 0;
    llvm::StringRef cls = "int";
    bool isSigned = !llvm::StringRef(name).starts_with("unsigned") && name != "_Bool";
    if (name == "char" || name == "signed char" || name == "unsigned char" || name == "_Bool")
      size = 1;
    else if (name == "short" || name == "unsigned short")
      size = 2;
    else if (name == "int" || name == "unsigned int")
      size = 4;
    else if (name == "long" || name == "unsigned long")
      size = win ? 4 : ptr;
    else if (name == "long long" || name == "unsigned long long")
      size = 8;
    else if (name == "__int128" || name == "unsigned __int128")
      size = 16;
    else if (name == "float")
      size = 4, cls = "fp";
    else if (name == "double")
      size = 8, cls = "fp";
    else if (name == "long double")
      size = win ? 8 : ptr == 8 ? 16 : 12, cls = "fp";
    else if (name == "void")
      cls = "void";
    json::Object b{{"size", int64_t(size)}, {"class", cls}};
    if (cls == "int")
      b["signed"] = isSigned;
    add("type", name, json::Object{{"def", json::Object{{"builtin", std::move(b)}}}}, false);
  }

  // A type name: the library's, or a <stdint.h> / <stddef.h> name it lacks.
  bool typeNamed(const std::string &name) {
    if (lib().definition(name))
      return true;
    unsigned ptr = lib().pointerSize();
    const char *ptrInt = ptr == 8 ? "long long" : "int";
    std::string to = llvm::StringSwitch<std::string>(name)
                         .Case("int8_t", "signed char")
                         .Case("uint8_t", "unsigned char")
                         .Case("int16_t", "short")
                         .Case("uint16_t", "unsigned short")
                         .Case("int32_t", "int")
                         .Case("uint32_t", "unsigned int")
                         .Case("int64_t", "long long")
                         .Case("uint64_t", "unsigned long long")
                         .Cases({"intptr_t", "ptrdiff_t", "ssize_t"}, ptrInt)
                         .Cases({"uintptr_t", "size_t"}, std::string("unsigned ") + ptrInt)
                         .Case("bool", "_Bool")
                         .Default("");
    if (to.empty())
      return false;
    ensureBuiltin(to);
    add("type", name, json::Object{{"def", json::Object{{"typedef", to}}}}, false);
    return true;
  }

  void skipParens() {
    // At '(': past the matching ')'.
    int depth = 0;
    do {
      if (is("("))
        ++depth;
      else if (is(")"))
        --depth;
      ++p;
    } while (depth > 0 && !at(Tok::End));
  }

  // Attributes, declspecs and SAL annotations (with their arguments).
  bool skipAnnotation() {
    if (at(Tok::Ident) && (cur().s == "__declspec" || cur().s == "__attribute__" ||
                           cur().s == "__attribute" || cur().s == "__pragma" ||
                           cur().s == "alignas" || cur().s == "_Alignas" || sal(cur().s))) {
      ++p;
      if (is("("))
        skipParens();
      return true;
    }
    if (at(Tok::Ident) && ignorable(cur().s)) {
      ++p;
      return true;
    }
    return false;
  }

  bool startsType() const {
    if (!at(Tok::Ident))
      return false;
    const std::string &w = cur().s;
    static const std::set<std::string> kw = {
        "const", "signed", "unsigned", "short", "long", "int", "char", "float", "double", "void",
        "_Bool", "bool", "struct", "union", "enum", "typedef", "__int8", "__int16", "__int32",
        "__int64", "__int128", "wchar_t"};
    return kw.count(w) || lib().definition(w) || ignorable(w) || sal(w) ||
           w == "__declspec" || w == "__attribute__";
  }

  //===--- Declaration specifiers ----------------------------------------===//

  std::optional<json::Value> specifiers(bool &isTypedef) {
    std::optional<json::Value> t;
    bool isConst = false;
    int sign = 0, shorts = 0, longs = 0, ints = 0, chars = 0, floats = 0, doubles = 0,
        voids = 0, bools = 0, int128 = 0;
    std::string fixed; // __int8 .. __int64
    bool any = false;
    for (;;) {
      if (skipAnnotation())
        continue;
      if (!at(Tok::Ident))
        break;
      const std::string w = cur().s;
      if (w == "typedef") {
        isTypedef = true;
      } else if (w == "const") {
        isConst = true;
      } else if (w == "signed" || w == "__signed__") {
        sign = 1;
      } else if (w == "unsigned") {
        sign = -1;
      } else if (w == "short") {
        ++shorts;
      } else if (w == "long") {
        ++longs;
      } else if (w == "int") {
        ++ints;
      } else if (w == "char") {
        ++chars;
      } else if (w == "float") {
        ++floats;
      } else if (w == "double") {
        ++doubles;
      } else if (w == "void") {
        ++voids;
      } else if (w == "_Bool") {
        ++bools;
      } else if (w == "__int128") {
        ++int128;
      } else if (w == "__int8" || w == "__int16" || w == "__int32" || w == "__int64") {
        fixed = w;
      } else if ((w == "struct" || w == "union" || w == "enum") && !t) {
        ++p;
        t = w == "enum" ? enumSpec() : recordSpec(w);
        if (!t)
          return std::nullopt;
        any = true;
        continue;
      } else if (!t && !(sign || shorts || longs || ints || chars || floats || doubles || voids ||
                         bools || int128 || !fixed.empty()) &&
                 typeNamed(w)) {
        t = json::Value(w);
      } else {
        break; // the declared name
      }
      any = true;
      ++p;
    }
    if (!t) {
      std::string b;
      if (!fixed.empty()) {
        b = fixed == "__int8" ? "char" : fixed == "__int16" ? "short" : fixed == "__int32" ? "int"
                                                                                           : "long long";
        if (sign < 0)
          b = "unsigned " + b;
        else if (fixed == "__int8")
          b = "signed char";
      } else if (voids) {
        b = "void";
      } else if (bools) {
        b = "_Bool";
      } else if (floats) {
        b = "float";
      } else if (doubles) {
        b = longs ? "long double" : "double";
      } else if (chars) {
        b = sign < 0 ? "unsigned char" : sign > 0 ? "signed char" : "char";
      } else if (int128) {
        b = sign < 0 ? "unsigned __int128" : "__int128";
      } else if (shorts || longs || ints || sign) {
        b = shorts ? "short" : longs >= 2 ? "long long" : longs ? "long" : "int";
        if (sign < 0)
          b = "unsigned " + b;
      } else {
        fail(any ? "a type is missing" : at(Tok::Ident) ? "unknown type '" + cur().s + "'"
                                                       : "expected a type, found '" + cur().s + "'");
        return std::nullopt;
      }
      ensureBuiltin(b);
      t = json::Value(b);
    }
    if (isConst)
      t = json::Object{{"const", std::move(*t)}};
    return t;
  }

  //===--- Records and enums ---------------------------------------------===//

  std::optional<json::Value> recordSpec(const std::string &kw) {
    while (skipAnnotation())
      ;
    std::string tag;
    if (at(Tok::Ident))
      tag = cur().s, ++p;
    while (skipAnnotation())
      ;
    std::string name = tag.empty() ? "" : kw + " " + tag;
    if (!is("{")) {
      if (tag.empty())
        return fail("expected a tag or '{' after '" + kw + "'"), std::nullopt;
      // A reference: declared (opaque) unless defined.
      if (!lib().definition(name))
        add("type", name, json::Object{{"def", json::Object{{"opaque", kw}}}}, false);
      return json::Value(name);
    }
    ++p;
    json::Array fields;
    uint64_t bit = 0, size = 0, align = 1;
    bool isUnion = kw == "union";
    // The bit-field unit in use (start bit, bits), for packing.
    uint64_t unitStart = 0, unitBits = 0;
    while (!is("}")) {
      if (at(Tok::End))
        return fail("missing '}' of " + (name.empty() ? kw : name)), std::nullopt;
      if (at(Tok::Directive)) {
        directive();
        continue;
      }
      if (is(";")) {
        ++p;
        continue;
      }
      bool td = false;
      auto ft = specifiers(td);
      if (!ft)
        return std::nullopt;
      bool first = true;
      // An anonymous member: an inline record with no declarator.
      if (is(";")) {
        const json::Object *o = ft->getAsObject();
        if (!o || !(o->get("struct") || o->get("union")))
          return fail("a member without a name"), std::nullopt;
        if (!placeField(fields, "", *ft, 0, false, isUnion, bit, size, align, unitStart, unitBits))
          return std::nullopt;
        ++p;
        continue;
      }
      while (first || is(",")) {
        if (!first)
          ++p;
        first = false;
        std::string fname;
        std::optional<json::Value> t = json::Value(*ft);
        if (!is(":"))
          t = declarator(*ft, fname, false);
        if (!t)
          return std::nullopt;
        uint64_t width = 0;
        bool isBits = false;
        if (is(":")) {
          ++p;
          auto w = expr();
          if (!w)
            return std::nullopt;
          width = uint64_t(*w);
          isBits = true;
        }
        if (!placeField(fields, fname, *t, width, isBits, isUnion, bit, size, align, unitStart,
                        unitBits))
          return std::nullopt;
      }
      if (!expect(";"))
        return std::nullopt;
    }
    ++p;
    uint64_t bytes = isUnion ? size : (bit + 7) / 8;
    bytes = (bytes + align - 1) / align * align;
    json::Object rec{{"size", int64_t(bytes)}, {"align", int64_t(align)},
                     {"fields", std::move(fields)}};
    if (name.empty())
      return json::Object{{kw, std::move(rec)}};
    add("type", name, json::Object{{"def", json::Object{{kw, std::move(rec)}}}});
    return json::Value(name);
  }

  bool placeField(json::Array &fields, const std::string &fname, const json::Value &t,
                  uint64_t width, bool isBits, bool isUnion, uint64_t &bit, uint64_t &size,
                  uint64_t &align, uint64_t &unitStart, uint64_t &unitBits) {
    TypeLibrary::Layout l = lib().layout(t);
    const json::Object *o = t.getAsObject();
    bool flexible = o && o->get("array") && !o->get("n");
    if (l.cls == TypeLibrary::Layout::Unknown ||
        (l.size == 0 && !flexible && l.cls != TypeLibrary::Layout::Array)) {
      std::string what = lib().spell(t);
      return fail("member '" + fname + "' has an incomplete type (" + what + ")");
    }
    uint64_t a = std::max<uint64_t>(1, l.align);
    if (pack)
      a = std::min<uint64_t>(a, pack);
    align = std::max(align, a);
    uint64_t at;
    if (isBits) {
      uint64_t ubits = l.size * 8;
      if (width == 0) {
        // : 0 closes the unit.
        bit = (bit + ubits - 1) / ubits * ubits;
        unitBits = 0;
        return true;
      }
      if (isUnion) {
        at = 0;
      } else {
        // MSVC: in the current unit if it is of the same size and has room,
        // else a new aligned unit. SysV (GCC, clang): at the next bit unless
        // that straddles a boundary of the type's size.
        bool sysv = lib().platform() != "windows";
        bool fits = sysv ? bit / ubits == (bit + width - 1) / ubits
                         : unitBits == ubits && bit + width <= unitStart + ubits;
        if (!fits) {
          bit = (bit + a * 8 - 1) / (a * 8) * (a * 8);
          unitStart = bit;
          unitBits = ubits;
        }
        at = bit;
        bit += width;
      }
    } else {
      unitBits = 0;
      at = isUnion ? 0 : (bit + a * 8 - 1) / (a * 8) * (a * 8);
      if (!isUnion)
        bit = at + l.size * 8;
    }
    size = std::max(size, isUnion ? (isBits ? (width + 7) / 8 : l.size) : (bit + 7) / 8);
    json::Array f{fname, t, int64_t(at)};
    if (isBits)
      f.push_back(int64_t(width));
    fields.push_back(std::move(f));
    return true;
  }

  std::optional<json::Value> enumSpec() {
    while (skipAnnotation())
      ;
    std::string tag;
    if (at(Tok::Ident))
      tag = cur().s, ++p;
    // enum E : unsigned char { ... } (C23 / C++).
    uint64_t size = 4;
    if (is(":")) {
      ++p;
      bool td = false;
      auto ut = specifiers(td);
      if (!ut)
        return std::nullopt;
      size = std::max<uint64_t>(1, lib().layout(*ut).size);
    }
    std::string name = tag.empty() ? "" : "enum " + tag;
    if (!is("{")) {
      if (tag.empty())
        return fail("expected a tag or '{' after 'enum'"), std::nullopt;
      if (!lib().definition(name))
        add("type", name,
            json::Object{{"def", json::Object{{"enum", json::Object{{"size", int64_t(size)},
                                                                     {"values", json::Array{}}}}}}},
            false);
      return json::Value(name);
    }
    ++p;
    json::Array values;
    int64_t next = 0;
    while (!is("}")) {
      if (!at(Tok::Ident))
        return fail("expected an enumerator, found '" + cur().s + "'"), std::nullopt;
      std::string e = cur().s;
      ++p;
      if (is("=")) {
        ++p;
        auto v = expr();
        if (!v)
          return std::nullopt;
        next = *v;
      }
      values.push_back(json::Array{e, next});
      constants[e] = next;
      add("const", e, json::Object{{"value", next}});
      ++next;
      if (is(","))
        ++p;
      else if (!is("}"))
        return fail("expected ',' or '}' in the enum, found '" + cur().s + "'"), std::nullopt;
    }
    ++p;
    json::Object en{{"size", int64_t(size)}, {"values", std::move(values)}};
    if (name.empty())
      return json::Object{{"enum", std::move(en)}};
    add("type", name, json::Object{{"def", json::Object{{"enum", std::move(en)}}}});
    return json::Value(name);
  }

  //===--- Declarators ---------------------------------------------------===//

  // After '(': a parenthesized declarator, not a parameter list.
  bool nestedDeclaratorAhead() const {
    const Tok &n = peek();
    if (n.k == Tok::Punct && (n.s == "*" || n.s == "(" || n.s == "^"))
      return true;
    if (n.k == Tok::Ident && callingConvention(n.s))
      return true;
    return false;
  }

  struct Suffix {
    bool isArray;
    std::optional<int64_t> n;
    json::Array params;
    std::vector<std::string> names;
    bool variadic = false;
  };

  std::optional<json::Value> declarator(json::Value t, std::string &name, bool abstract) {
    for (;;) {
      if (skipAnnotation())
        continue;
      if (is("*") || is("&")) {
        ++p;
        t = json::Object{{"ptr", std::move(t)}};
        continue;
      }
      if (isWord("const")) {
        ++p; // a const pointer: the pointer's qualifier, not the pointee's
        continue;
      }
      break;
    }
    size_t innerStart = 0;
    if (is("(") && nestedDeclaratorAhead()) {
      innerStart = p + 1;
      skipParens();
    } else if (at(Tok::Ident) && !abstract) {
      name = cur().s;
      ++p;
    } else if (at(Tok::Ident) && abstract && !startsType()) {
      name = cur().s; // a parameter name
      ++p;
    }
    std::vector<Suffix> sfx;
    for (;;) {
      if (is("[")) {
        ++p;
        Suffix s{true, std::nullopt, {}, {}, false};
        while (isWord("const") || isWord("static"))
          ++p;
        if (!is("]")) {
          auto v = expr();
          if (!v)
            return std::nullopt;
          s.n = *v;
        }
        if (!expect("]"))
          return std::nullopt;
        sfx.push_back(std::move(s));
        continue;
      }
      if (is("(")) {
        ++p;
        Suffix s{false, std::nullopt, {}, {}, false};
        if (isWord("void") && peek().k == Tok::Punct && peek().s == ")")
          p += 1;
        while (!is(")")) {
          if (is("...")) {
            ++p;
            s.variadic = true;
            break;
          }
          bool td = false;
          auto pt = specifiers(td);
          if (!pt)
            return std::nullopt;
          std::string pn;
          auto d = declarator(*pt, pn, true);
          if (!d)
            return std::nullopt;
          // Arrays and functions as parameters are pointers.
          if (const json::Object *o = d->getAsObject()) {
            if (const json::Value *e = o->get("array"))
              d = json::Object{{"ptr", json::Value(*e)}};
            else if (o->get("fn"))
              d = json::Object{{"ptr", std::move(*d)}};
          }
          s.params.push_back(std::move(*d));
          s.names.push_back(pn);
          if (is(","))
            ++p;
          else if (!is(")"))
            return fail("expected ',' or ')' in the parameters, found '" + cur().s + "'"),
                   std::nullopt;
        }
        if (!expect(")"))
          return std::nullopt;
        sfx.push_back(std::move(s));
        while (skipAnnotation())
          ;
        continue;
      }
      break;
    }
    for (size_t i = sfx.size(); i-- > 0;) {
      Suffix &s = sfx[i];
      if (s.isArray) {
        json::Object a{{"array", std::move(t)}};
        if (s.n)
          a["n"] = *s.n;
        t = std::move(a);
      } else {
        lastParamNames = s.names;
        t = json::Object{{"fn", json::Object{{"ret", std::move(t)},
                                             {"params", std::move(s.params)},
                                             {"variadic", s.variadic}}}};
      }
    }
    if (innerStart) {
      size_t after = p;
      p = innerStart;
      auto r = declarator(std::move(t), name, abstract);
      if (!r)
        return std::nullopt;
      if (!is(")"))
        return fail("expected ')' in the declarator, found '" + cur().s + "'"), std::nullopt;
      p = after;
      return r;
    }
    return t;
  }

  json::Object funcEntry(const std::string &name, const json::Object &fn) {
    json::Array params;
    if (const json::Array *ps = fn.getArray("params"))
      for (size_t i = 0; i < ps->size(); ++i)
        params.push_back(json::Object{
            {"name", i < lastParamNames.size() ? lastParamNames[i] : std::string()},
            {"type", (*ps)[i]}});
    json::Object o{{"name", name},
                   {"params", std::move(params)},
                   {"variadic", fn.getBoolean("variadic").value_or(false)}};
    if (const json::Value *r = fn.get("ret"))
      o["ret"] = *r;
    return o;
  }

  //===--- Constant expressions ------------------------------------------===//

  std::optional<int64_t> expr() { return binary(0); }

  static int precedence(llvm::StringRef op) {
    return llvm::StringSwitch<int>(op)
        .Case("|", 1)
        .Case("^", 2)
        .Case("&", 3)
        .Cases({"<<", ">>"}, 4)
        .Cases({"+", "-"}, 5)
        .Cases({"*", "/", "%"}, 6)
        .Default(-1);
  }

  std::optional<int64_t> binary(int minPrec) {
    auto l = unary();
    if (!l)
      return std::nullopt;
    while (at(Tok::Punct) && precedence(cur().s) > minPrec) {
      std::string op = cur().s;
      int prec = precedence(op);
      ++p;
      auto r = binary(prec);
      if (!r)
        return std::nullopt;
      int64_t a = *l, b = *r;
      if ((op == "/" || op == "%") && b == 0)
        return fail("division by zero"), std::nullopt;
      l = op == "|"    ? a | b
          : op == "^"  ? a ^ b
          : op == "&"  ? a & b
          : op == "<<" ? int64_t(uint64_t(a) << (b & 63))
          : op == ">>" ? a >> (b & 63)
          : op == "+"  ? a + b
          : op == "-"  ? a - b
          : op == "*"  ? a * b
          : op == "/"  ? a / b
                       : a % b;
    }
    return l;
  }

  std::optional<int64_t> unary() {
    if (is("-") || is("~") || is("!") || is("+")) {
      std::string op = cur().s;
      ++p;
      auto v = unary();
      if (!v)
        return std::nullopt;
      return op == "-" ? -*v : op == "~" ? ~*v : op == "!" ? int64_t(!*v) : *v;
    }
    if (is("(")) {
      // A cast "(DWORD)5" or a parenthesized expression.
      size_t save = p;
      ++p;
      if (startsType() && !constants.count(cur().s)) {
        bool td = false;
        std::string n;
        auto t = specifiers(td);
        if (t && declarator(*t, n, true) && is(")")) {
          ++p;
          return unary();
        }
        error.clear();
        p = save + 1;
      }
      auto v = expr();
      if (!v || !expect(")"))
        return std::nullopt;
      return v;
    }
    if (at(Tok::Num)) {
      int64_t v = int64_t(cur().v);
      ++p;
      return v;
    }
    if (isWord("sizeof")) {
      ++p;
      if (!expect("("))
        return std::nullopt;
      bool td = false;
      std::string n;
      auto t = specifiers(td);
      if (!t)
        return std::nullopt;
      auto d = declarator(*t, n, true);
      if (!d || !expect(")"))
        return std::nullopt;
      return int64_t(lib().layout(*d).size);
    }
    if (at(Tok::Ident)) {
      std::string w = cur().s;
      ++p;
      if (auto it = constants.find(w); it != constants.end())
        return it->second;
      if (const json::Object *c = lib().entry(TypeLibrary::Const, w))
        if (auto v = c->getInteger("value"))
          return *v;
      return fail("unknown constant '" + w + "'"), std::nullopt;
    }
    return fail("expected a constant, found '" + cur().s + "'"), std::nullopt;
  }

  //===--- Top level -----------------------------------------------------===//

  void directive() {
    const Tok &d = cur();
    ++p;
    llvm::StringRef s = llvm::StringRef(d.s).trim();
    if (s.consume_front("define")) {
      s = s.ltrim();
      llvm::StringRef name = s.take_while([](char c) { return isalnum(uint8_t(c)) || c == '_'; });
      llvm::StringRef body = s.drop_front(name.size());
      if (name.empty() || body.starts_with("("))
        return; // function-like macros are not constants
      Parser sub(lib());
      sub.constants = constants;
      std::string err;
      if (!sub.load(body, err) || sub.at(Tok::End))
        return;
      auto v = sub.expr();
      if (!v || !sub.at(Tok::End))
        return; // not an integer constant: ignored
      constants[name.str()] = *v;
      add("const", name, json::Object{{"value", *v}});
      return;
    }
    if (s.consume_front("pragma")) {
      s = s.ltrim();
      if (!s.consume_front("pack"))
        return;
      // pack(N), pack(push, N), pack(pop), pack().
      llvm::StringRef args = s.ltrim().drop_front().take_until([](char c) { return c == ')'; });
      llvm::SmallVector<llvm::StringRef, 3> parts;
      args.split(parts, ',');
      unsigned n = 0;
      bool push = false, pop = false;
      for (llvm::StringRef a : parts) {
        a = a.trim();
        if (a == "push")
          push = true;
        else if (a == "pop")
          pop = true;
        else
          a.getAsInteger(0, n);
      }
      if (push)
        packStack.push_back(pack);
      if (pop) {
        pack = packStack.empty() ? 0 : packStack.back();
        if (!packStack.empty())
          packStack.pop_back();
      }
      if (n || (!push && !pop))
        pack = n;
    }
  }

  bool top() {
    if (at(Tok::Directive)) {
      directive();
      return true;
    }
    if (is(";")) {
      ++p;
      return true;
    }
    bool isTypedef = false;
    auto t = specifiers(isTypedef);
    if (!t)
      return false;
    if (is(";")) {
      ++p;
      return true; // a record or enum definition alone
    }
    for (bool first = true; first || is(","); first = false) {
      if (!first)
        ++p;
      std::string name;
      lastParamNames.clear();
      auto d = declarator(*t, name, false);
      if (!d)
        return false;
      if (name.empty())
        return fail("a declaration without a name");
      const json::Object *o = d->getAsObject();
      if (isTypedef) {
        add("type", name, json::Object{{"def", json::Object{{"typedef", std::move(*d)}}}});
      } else if (o && o->getObject("fn")) {
        json::Object f = funcEntry(name, *o->getObject("fn"));
        f.erase("name");
        add("func", name, f);
      } else {
        return fail("'" + name + "': only types and functions can be declared here (apply a type to a global instead)");
      }
    }
    if (is("{"))
      return fail("function bodies are not supported");
    return expect(";");
  }
};

} // namespace

CDeclResult kraftwerk::service::parseCDeclarations(llvm::StringRef text, const TypeLibrary &lib) {
  Parser p(lib);
  return p.run(text);
}

std::optional<json::Object> kraftwerk::service::parseCFunction(llvm::StringRef text,
                                                               const TypeLibrary &lib,
                                                               std::string &error,
                                                               std::string *extra) {
  Parser p(lib);
  auto r = p.function(text, error);
  if (extra)
    *extra = p.entries();
  return r;
}

std::optional<json::Value> kraftwerk::service::parseCTypeName(llvm::StringRef text,
                                                              const TypeLibrary &lib,
                                                              std::string &error,
                                                              std::string *extra) {
  Parser p(lib);
  auto r = p.typeName(text, error);
  if (extra)
    *extra = p.entries();
  return r;
}
