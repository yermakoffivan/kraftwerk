"""Type libraries from C headers through libclang (docs/types-design.md).

One translation unit per public header on top of a common base, merged in
order (the first definition wins), so headers that clash with each other
only lose themselves. For each target it records every external function
(named, typed parameters), every type a function or another type refers to
(the closure: typedefs, records with the target's layout, enums, builtins
with their sizes), integer constant macros, and the public header that
declares each entry.
"""

import ast
import os
import re
import subprocess
import sys

import clang.cindex as ci

from typelib import Library

TK = ci.TypeKind
CK = ci.CursorKind

BUILTINS = {
    TK.VOID: ("void", "void", False),
    TK.BOOL: ("_Bool", "int", False),
    TK.CHAR_U: ("char", "int", False),
    TK.CHAR_S: ("char", "int", True),
    TK.SCHAR: ("signed char", "int", True),
    TK.UCHAR: ("unsigned char", "int", False),
    TK.WCHAR: ("wchar_t", "int", False),
    TK.CHAR16: ("char16_t", "int", False),
    TK.CHAR32: ("char32_t", "int", False),
    TK.SHORT: ("short", "int", True),
    TK.USHORT: ("unsigned short", "int", False),
    TK.INT: ("int", "int", True),
    TK.UINT: ("unsigned int", "int", False),
    TK.LONG: ("long", "int", True),
    TK.ULONG: ("unsigned long", "int", False),
    TK.LONGLONG: ("long long", "int", True),
    TK.ULONGLONG: ("unsigned long long", "int", False),
    TK.INT128: ("__int128", "int", True),
    TK.UINT128: ("unsigned __int128", "int", False),
    TK.HALF: ("_Float16", "fp", True),
    TK.FLOAT: ("float", "fp", True),
    TK.DOUBLE: ("double", "fp", True),
    TK.LONGDOUBLE: ("long double", "fp", True),
    TK.FLOAT128: ("__float128", "fp", True),
}
for _name in ("FLOAT16", "BFLOAT16"):
    if hasattr(TK, _name):
        BUILTINS[getattr(TK, _name)] = ("_Float16" if _name == "FLOAT16" else "__bf16", "fp", True)

# Words that may appear in a cast inside a constant macro.
CAST_WORDS = {"unsigned", "signed", "int", "long", "short", "char", "const", "volatile",
              "void", "struct", "__int64", "__int32", "__int16", "__int8", "*"}

CALLING_CONV = {2: "stdcall", 3: "fastcall", 4: "thiscall", 5: "pascal", 12: "vectorcall"}


_RESOURCE = None


def gen_resource_dir():
    global _RESOURCE
    if _RESOURCE is None:
        _RESOURCE = resource_include()
    return _RESOURCE


def resource_include():
    out = subprocess.run(["clang", "-print-resource-dir"], capture_output=True,
                         text=True, check=True).stdout.strip()
    return os.path.join(out, "include")


def is_anonymous(cur):
    """No tag of its own: unnamed, or `typedef struct { ... } X` (which
    clang reports under the typedef's name, but `struct X` does not exist)."""
    s = cur.spelling or ""
    try:
        if cur.is_anonymous():
            return True
    except Exception:
        pass
    if not s or "(unnamed" in s or "(anonymous" in s:
        return True
    if cur.kind in (CK.STRUCT_DECL, CK.UNION_DECL, CK.ENUM_DECL, CK.CLASS_DECL):
        return not cur.type.spelling.startswith(("struct ", "union ", "enum ", "class "))
    return False


class Target:
    """What to parse and how: one platform and architecture."""

    def __init__(self, platform, arch, pointer, args, include_dirs, base, headers,
                 internal=(), sources=(), strip_param_underscores=False, umbrellas=(),
                 preferred=None, case_insensitive=False):
        self.platform, self.arch, self.pointer = platform, arch, pointer
        self.args, self.include_dirs = list(args), list(include_dirs)
        self.base, self.headers = base.split(), headers.split()
        # Path prefixes (relative to an include dir) of headers no program
        # includes directly ("bits/"): their declarations are attributed to
        # the public header whose translation unit brought them in.
        self.internal = tuple(internal)
        self.sources = list(sources)
        self.strip_param_underscores = strip_param_underscores
        self.umbrellas = list(umbrellas)
        self.preferred = dict(preferred or {})
        # Windows: header names are case-insensitive, written in lowercase.
        self.case_insensitive = case_insensitive


class Collector:
    def __init__(self, target, lib):
        self.t, self.lib = target, lib
        self.tu_header = None
        self.pending = []
        self.typedef_names = set()
        self.macro_tokens = {}    # name -> (tokens, header)
        self.enum_values = {}     # enumerator -> value

    # ------------------------------------------------------------ headers
    def rel(self, path):
        best = None
        for d in self.t.include_dirs:
            d = os.path.join(d, "")
            if path.startswith(d) and (best is None or len(d) > len(best)):
                best = d
        if not best:
            return None
        r = path[len(best):].replace("\\", "/")
        return r.lower() if self.t.case_insensitive else r

    def header_of(self, cur):
        f = cur.location.file
        if f is None:
            return self.tu_header
        r = self.rel(f.name)
        if r is None:
            return self.tu_header
        if r in self.t.preferred:
            return self.t.preferred[r]
        if r.startswith(self.t.internal):
            return self.tu_header or r
        return r

    def in_scope(self, cur):
        f = cur.location.file
        return f is not None and self.rel(f.name) is not None

    # ------------------------------------------------------------- types
    def builtin(self, t):
        k = t.get_canonical().kind if t.kind not in BUILTINS else t.kind
        name, cls, signed = BUILTINS[k]
        size = t.get_canonical().get_size()
        d = {"builtin": {"size": max(size, 0) if name != "void" else 0, "class": cls}}
        if cls == "int":
            d["builtin"]["signed"] = signed
        self.lib.add_type(name, d)
        return name

    def texpr(self, t):
        e = self._texpr(t)
        if t.is_const_qualified() and not (isinstance(e, dict) and "const" in e):
            return {"const": e}
        return e

    def _texpr(self, t):
        k = t.kind
        if k == TK.ELABORATED:
            return self._texpr(t.get_named_type())
        if k == TK.ATTRIBUTED and hasattr(t, "get_modified_type"):
            return self.texpr(t.get_modified_type())
        if k == TK.TYPEDEF:
            d = t.get_declaration()
            name = d.spelling
            if name not in self.lib.types:
                self.pending.append(("typedef", d))
                self.typedef_names.add(name)
            return name
        if k in (TK.RECORD, TK.ENUM):
            d = t.get_declaration()
            if is_anonymous(d):
                return self.record_def(d, t) if k == TK.RECORD else self.enum_def(d)
            name = self.tag(d)
            if name not in self.lib.types:
                self.pending.append(("tag", d))
            return name
        if k in (TK.POINTER, TK.BLOCKPOINTER, TK.LVALUEREFERENCE, TK.RVALUEREFERENCE):
            return {"ptr": self.texpr(t.get_pointee())}
        if k == TK.CONSTANTARRAY:
            return {"array": self.texpr(t.element_type), "n": t.element_count}
        if k in (TK.INCOMPLETEARRAY, TK.VARIABLEARRAY, TK.DEPENDENTSIZEDARRAY):
            return {"array": self.texpr(t.element_type)}
        if k in (TK.VECTOR,) or (hasattr(TK, "EXTVECTOR") and k == TK.EXTVECTOR):
            return {"array": self.texpr(t.element_type), "n": t.element_count, "vector": True}
        if k == TK.FUNCTIONPROTO:
            return {"fn": {"ret": self.texpr(t.get_result()),
                           "params": [self.texpr(a) for a in t.argument_types()],
                           "variadic": t.is_function_variadic()}}
        if k == TK.FUNCTIONNOPROTO:
            return {"fn": {"ret": self.texpr(t.get_result()), "params": [], "variadic": True}}
        if k in BUILTINS:
            return self.builtin(t)
        c = t.get_canonical()
        if c.kind != k:
            return self.texpr(c)
        return self.builtin_named("int", 4, "int", True)

    def builtin_named(self, name, size, cls, signed):
        self.lib.add_type(name, {"builtin": {"size": size, "class": cls, "signed": signed}})
        return name

    def enum_def(self, d):
        dd = d.get_definition() or d
        vals = [[e.spelling, e.enum_value] for e in dd.get_children()
                if e.kind == CK.ENUM_CONSTANT_DECL]
        return {"enum": {"size": max(d.type.get_size(), 0), "values": vals}}

    def tag(self, d):
        kw = {CK.STRUCT_DECL: "struct", CK.UNION_DECL: "union", CK.ENUM_DECL: "enum",
              CK.CLASS_DECL: "struct"}.get(d.kind, "struct")
        return f"{kw} {d.spelling}"

    def record_def(self, d, t):
        dd = d.get_definition()
        kw = "union" if d.kind == CK.UNION_DECL else "struct"
        if dd is None or t.get_size() < 0:
            return {"opaque": kw}
        fields = []
        for f in t.get_canonical().get_fields():
            ft = f.type
            # On a field, is_anonymous() says whether its *type* is; an
            # anonymous member (union { ... };) is spelled "(anonymous ...)".
            s = f.spelling or ""
            name = "" if not s or "(anonymous" in s or "(unnamed" in s else s
            off = f.get_field_offsetof()
            entry = [name, self.texpr(ft), off]
            if f.is_bitfield():
                entry.append(f.get_bitfield_width())
            fields.append(entry)
        return {kw: {"size": t.get_size(), "align": t.get_align(), "fields": fields}}

    def define_pending(self):
        while self.pending:
            kind, d = self.pending.pop()
            if kind == "typedef":
                name = d.spelling
                if name in self.lib.types:
                    continue
                # Reserve the name first (recursive types through pointers).
                self.lib.types[name] = {"def": {"opaque": "typedef"}, "header": None}
                ut = d.underlying_typedef_type
                self.lib.types[name] = {"def": {"typedef": self.texpr(ut)}, "header": self.header_of(d)}
            else:
                name = self.tag(d)
                old = self.lib.types.get(name)
                if old is not None and "opaque" not in old["def"]:
                    continue
                if d.kind == CK.ENUM_DECL:
                    self.lib.types[name] = {"def": self.enum_def(d), "header": self.header_of(d)}
                else:
                    self.lib.types[name] = {"def": {"opaque": "struct"}, "header": self.header_of(d)}
                    rd = self.record_def(d, d.type)
                    self.lib.types[name] = {"def": rd, "header": self.header_of(d.get_definition() or d)}

    # --------------------------------------------------------- declarations
    def visit(self, cur, inline):
        for c in cur.get_children():
            k = c.kind
            if k == CK.LINKAGE_SPEC:
                self.visit(c, inline)
                continue
            if k == CK.MACRO_DEFINITION:
                if self.in_scope(c) and c.spelling not in self.macro_tokens:
                    self.note_macro(c)
                continue
            if not self.in_scope(c):
                continue
            if k == CK.FUNCTION_DECL:
                self.function(c, inline)
            elif k == CK.TYPEDEF_DECL:
                if c.spelling not in self.lib.types:
                    self.pending.append(("typedef", c))
                    self.typedef_names.add(c.spelling)
            elif k in (CK.STRUCT_DECL, CK.UNION_DECL, CK.ENUM_DECL) and not is_anonymous(c):
                if c.is_definition():
                    self.pending.append(("tag", c))
                if k == CK.ENUM_DECL:
                    for e in c.get_children():
                        if e.kind == CK.ENUM_CONSTANT_DECL:
                            self.enum_values.setdefault(e.spelling, e.enum_value)
            elif k == CK.ENUM_DECL:
                for e in c.get_children():
                    if e.kind == CK.ENUM_CONSTANT_DECL:
                        self.enum_values.setdefault(e.spelling, e.enum_value)
                        self.lib.add_const(e.spelling, e.enum_value, self.header_of(c))
            self.define_pending()

    def function(self, c, inline):
        name = c.spelling
        if name.startswith("__builtin") or name in self.lib.funcs:
            return
        external = c.linkage == ci.LinkageKind.EXTERNAL
        if not external:
            # Static inline wrappers describe an exported function of the
            # same name where there is one: declarations win.
            inline.setdefault(name, c)
            return
        self.lib.add_func(name, self.func_record(c))

    def func_record(self, c):
        params = []
        for i, a in enumerate(c.get_arguments()):
            pname = a.spelling
            if self.t.strip_param_underscores:
                pname = pname.lstrip("_")
            params.append({"name": pname or f"arg{i}", "type": self.texpr(a.type)})
        ft = c.type
        rec = {"ret": self.texpr(c.result_type), "params": params,
               "variadic": ft.kind == TK.FUNCTIONPROTO and ft.is_function_variadic()}
        h = self.header_of(c)
        if h:
            rec["header"] = h
        try:
            cc = ci.conf.lib.clang_getFunctionTypeCallingConv(ft)
            if self.t.arch == "x86" and cc in CALLING_CONV:
                rec["cc"] = CALLING_CONV[cc]
        except Exception:
            pass
        self.define_pending()
        return rec

    # ------------------------------------------------------------- macros
    def note_macro(self, c):
        name = c.spelling
        if name.startswith("_"):
            return
        try:
            if ci.conf.lib.clang_Cursor_isMacroFunctionLike(c):
                return
        except Exception:
            pass
        toks = [t.spelling for t in c.get_tokens()][1:]
        if toks:
            self.macro_tokens[name] = (toks, self.header_of(c))

    def eval_macros(self):
        memo = {}

        def value(name, depth=0):
            if name in memo:
                return memo[name]
            memo[name] = None
            if name in self.enum_values:
                memo[name] = self.enum_values[name]
                return memo[name]
            ent = self.macro_tokens.get(name)
            if ent is None or depth > 20:
                return None
            v = evaluate(ent[0], lambda n: value(n, depth + 1), self.typedef_names)
            memo[name] = v
            return v

        for name, (toks, header) in self.macro_tokens.items():
            v = value(name)
            if v is not None and -(1 << 63) <= v < (1 << 64):
                self.lib.add_const(name, v, header)


INT_LITERAL = re.compile(r"^(0[xX][0-9a-fA-F]+|0[bB][01]+|[0-9]+)(?:[uUlL]*|[uU]?i64)$")


def int_literal(tok):
    m = INT_LITERAL.match(tok)
    if not m:
        return None
    lit = m.group(1).lower()
    if lit.startswith("0x"):
        return int(lit, 16)
    if lit.startswith("0b"):
        return int(lit[2:], 2)
    if len(lit) > 1 and lit.startswith("0"):
        return int(lit, 8)
    return int(lit)


def evaluate(tokens, lookup, typedef_names):
    """An integer constant expression of macro tokens, or None."""
    out = []
    i = 0
    n = len(tokens)
    while i < n:
        tok = tokens[i]
        if tok == "(":
            # A cast: "(" type words ")" followed by an operand.
            j = i + 1
            while j < n and (tokens[j] in CAST_WORDS or tokens[j] in typedef_names):
                j += 1
            if j > i + 1 and j < n and tokens[j] == ")" and j + 1 < n and tokens[j + 1] not in (
                    ")", "|", "&", "+", "*", "/", "%", "<<", ">>", "^", ","):
                i = j + 1
                continue
            out.append("(")
        elif tok[0].isdigit():
            v = int_literal(tok)
            if v is None:
                return None
            out.append(str(v))
        elif tok[0].isalpha() or tok[0] == "_":
            v = lookup(tok)
            if v is None:
                return None
            out.append(f"({v})")
        elif tok in ("+", "-", "*", "/", "%", "<<", ">>", "|", "&", "^", "~", ")"):
            out.append(tok)
        else:
            return None
        i += 1
    if not out:
        return None
    src = " ".join(out).replace("/", "//")
    try:
        tree = ast.parse(src, mode="eval")
    except SyntaxError:
        return None
    allowed = (ast.Expression, ast.BinOp, ast.UnaryOp, ast.Constant, ast.Add, ast.Sub, ast.Mult,
               ast.FloorDiv, ast.Mod, ast.LShift, ast.RShift, ast.BitOr, ast.BitAnd, ast.BitXor,
               ast.Invert, ast.USub, ast.UAdd)
    for node in ast.walk(tree):
        if not isinstance(node, allowed):
            return None
        if isinstance(node, ast.Constant) and not isinstance(node.value, int):
            return None
        if isinstance(node, ast.BinOp) and isinstance(node.op, ast.LShift):
            if isinstance(node.right, ast.Constant) and node.right.value > 128:
                return None
    try:
        return int(eval(compile(tree, "<macro>", "eval"), {"__builtins__": {}}))
    except Exception:
        return None


def parse(src, args, detailed=True):
    opts = ci.TranslationUnit.PARSE_SKIP_FUNCTION_BODIES
    if detailed:
        opts |= ci.TranslationUnit.PARSE_DETAILED_PROCESSING_RECORD
    return ci.Index.create().parse("types.c", args=args + ["-ferror-limit=0"],
                                   unsaved_files=[("types.c", src)], options=opts)


def exists(target, h):
    def one(p):
        for d in target.include_dirs:
            if os.path.exists(os.path.join(d, p)):
                return True
            if target.case_insensitive:
                folder, name = os.path.split(os.path.join(d, p))
                if os.path.isdir(folder) and name.lower() in (e.lower() for e in os.listdir(folder)):
                    return True
        return False
    return all(one(p) for p in h.split("+"))


def generate(target, lib=None, log=sys.stderr):
    """Parses the target's headers into `lib` (a new Library if None)."""
    lib = lib or Library(target.platform, target.arch, target.pointer, target.sources)
    col = Collector(target, lib)
    missing = sorted(h for h in target.base + target.headers if not exists(target, h))
    if missing:
        print(f"{target.platform}-{target.arch}: skipping missing headers: {' '.join(missing)}", file=log)
    base_src = "".join(f"#include <{h}>\n" for h in target.base if exists(target, h))
    inline = {}
    failed = []
    for h in [None] + [h for h in target.headers if exists(target, h)]:
        src = base_src + "".join(f"#include <{p}>\n" for p in (h.split("+") if h else []))
        tu = parse(src, target.args)
        errors = [d for d in tu.diagnostics if d.severity >= ci.Diagnostic.Error]
        if errors:
            failed.append(f"{h or 'base'} ({errors[0]})")
            if h is None:
                break
            continue
        col.tu_header = h.split("+")[-1] if h else None
        col.visit(tu.cursor, inline)
    for name, c in inline.items():
        if name not in lib.funcs:
            col.tu_header = None
            lib.add_func(name, col.func_record(c))
    col.eval_macros()
    for f in failed:
        print(f"{target.platform}-{target.arch}: left out {f}", file=log)
    # Umbrella headers: the headers each one includes (directly or not).
    for u in target.umbrellas:
        if not exists(target, u):
            continue
        tu = parse(f"#include <{u}>\n", target.args, detailed=False)
        covers = set()
        for inc in tu.get_includes():
            r = col.rel(inc.include.name)
            # Not the compiler's own headers (clang's __stddef_*.h and the like).
            if r and r != u and not r.startswith(target.internal) and not r.startswith("__") \
                    and not inc.include.name.startswith(gen_resource_dir()):
                covers.add(r)
        lib.umbrellas[u] = covers
    missing_types = lib.check()
    if missing_types:
        print(f"{target.platform}-{target.arch}: {len(missing_types)} referenced types undefined, "
              f"e.g. {missing_types[:5]}", file=log)
    return lib
