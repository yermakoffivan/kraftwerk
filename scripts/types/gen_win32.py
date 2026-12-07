"""Annotations from win32metadata (Windows.Win32.winmd) on a Windows type
library generated from the SDK headers: which DLL exports each function,
parameter direction and optionality, does-not-return, and constant sets
(the metadata's enums) for parameters, returns and struct fields.

The headers stay the source of names, types and layouts; the metadata only
adds what headers cannot say.
"""

import struct

import winmd

ENUM_BASE = ("System", "Enum")
# Bindings the metadata leaves out: a new set made of existing enums, and
# the parameters ("function.parameter") that take it.
OVERRIDES = {
    "FILE_GENERIC_ACCESS_RIGHTS": {
        "union": ["GENERIC_ACCESS_RIGHTS", "FILE_ACCESS_RIGHTS"],
        "params": ["CreateFileA.dwDesiredAccess", "CreateFileW.dwDesiredAccess",
                   "CreateFile2.dwDesiredAccess", "CreateFileTransactedA.dwDesiredAccess",
                   "CreateFileTransactedW.dwDesiredAccess", "ReOpenFile.dwDesiredAccess"],
    },
}

UNDERLYING = {"i8": "signed char", "u8": "unsigned char", "i16": "short", "u16": "unsigned short",
              "i32": "int", "u32": "unsigned int", "i64": "long long", "u64": "unsigned long long"}


def ser_string(blob, pos):
    if blob[pos] == 0xFF:
        return None, pos + 1
    n, pos = winmd.compressed(blob, pos)
    return blob[pos:pos + n].decode("utf-8", "replace"), pos + n


class Win32Metadata:
    def __init__(self, path):
        md = self.md = winmd.Metadata(path)
        # Custom attributes by owner: (table, row) -> [(name, value blob)].
        self.attrs = {}
        for ca in md.tables.get("CustomAttribute", []):
            table, idx = ca["Type"]
            name = None
            if table == "MemberRef":
                mr = md.row("MemberRef", idx)
                ptab, prow = mr["Class"]
                if ptab == "TypeRef":
                    name = md.row("TypeRef", prow)["Name"]
            elif table == "MethodDef":
                name = "?"
            if name:
                self.attrs.setdefault(ca["Parent"], []).append((name, ca["Value"]))
        self.constants = {c["Parent"]: c for c in md.tables.get("Constant", [])}
        self._enums()
        self._functions()
        self._structs()
        self._overrides()

    def attr(self, owner, name):
        for n, v in self.attrs.get(owner, []):
            if n == name:
                return v
        return None

    def attr_string(self, owner, name):
        v = self.attr(owner, name)
        if v is None or len(v) < 3:
            return None
        s, _ = ser_string(v, 2)
        return s

    # -------------------------------------------------------------- enums
    def _enums(self):
        md = self.md
        franges = md.ranges("TypeDef", "FieldList", "Field")
        self.enums = {}       # name -> {"flags", "type", "values"}
        self.typedef_rows = {}
        for i, td in enumerate(md.tables["TypeDef"]):
            self.typedef_rows.setdefault((td["Namespace"], td["Name"]), i + 1)
            if winmd.type_name(md, td["Extends"]) != ENUM_BASE:
                continue
            values, base = [], "u32"
            s, e = franges[i]
            for fi in range(s, e):
                f = md.row("Field", fi)
                if f["Name"] == "value__":
                    t = winmd.field_type(md, f["Signature"])
                    base = t[1] if t[0] == "prim" else base
                    continue
                c = self.constants.get(("Field", fi))
                if c is not None:
                    v = winmd.constant_value(c)
                    if isinstance(v, int):
                        values.append([f["Name"], v])
            flags = self.attr(("TypeDef", i + 1), "FlagsAttribute") is not None
            name = td["Name"]
            if name not in self.enums and values:
                self.enums[name] = {"flags": flags, "type": UNDERLYING.get(base, "unsigned int"),
                                    "values": values}

    def enum_of(self, t):
        """The enum a parameter or field type names (also through one pointer)."""
        if t[0] == "named" and t[2] in self.enums:
            return t[2]
        return None

    # ---------------------------------------------------------- functions
    def _functions(self):
        md = self.md
        prange = md.ranges("MethodDef", "ParamList", "Param")
        dll = {}
        for im in md.tables.get("ImplMap", []):
            table, idx = im["MemberForwarded"]
            if table == "MethodDef":
                mod = md.row("ModuleRef", im["ImportScope"])
                dll[idx] = (mod["Name"].lower() if mod else None, bool(im["MappingFlags"] & 0x40))
        self.functions = {}
        for i, m in enumerate(md.tables["MethodDef"]):
            if i + 1 not in dll:
                continue
            name = m["Name"]
            if name in self.functions:
                continue
            (ret, ptypes), _ = winmd.parse_method_sig(md, m["Signature"])
            params, ret_enum = [], self.enum_of(ret)
            s, e = prange[i]
            rows = {md.row("Param", j)["Sequence"]: (j, md.row("Param", j)) for j in range(s, e)}
            if 0 in rows:
                ret_enum = self.attr_string(("Param", rows[0][0]), "AssociatedEnumAttribute") or ret_enum
            for k, t in enumerate(ptypes):
                j, p = rows.get(k + 1, (None, None))
                ann = {}
                if p is not None:
                    fl = p["Flags"]
                    if fl & winmd.PARAM_IN and fl & winmd.PARAM_OUT:
                        ann["dir"] = "inout"
                    elif fl & winmd.PARAM_OUT:
                        ann["dir"] = "out"
                    elif fl & winmd.PARAM_IN:
                        ann["dir"] = "in"
                    if fl & winmd.PARAM_OPTIONAL:
                        ann["opt"] = True
                    ann["name"] = p["Name"]
                    assoc = self.attr_string(("Param", j), "AssociatedEnumAttribute")
                else:
                    assoc = None
                en = assoc or self.enum_of(t)
                if en in self.enums:
                    ann["consts"] = en
                params.append(ann)
            rec = {"dll": dll[i + 1][0], "params": params}
            if ret_enum in self.enums:
                rec["ret_consts"] = ret_enum
            if self.attr(("MethodDef", i + 1), "DoesNotReturnAttribute") is not None:
                rec["noreturn"] = True
            if dll[i + 1][1]:
                rec["lasterror"] = True
            self.functions[name] = rec

    def _overrides(self):
        for name, o in OVERRIDES.items():
            parts = [self.enums[e] for e in o["union"] if e in self.enums]
            if not parts:
                continue
            seen, values = set(), []
            for p in parts:
                for v in p["values"]:
                    if v[0] not in seen:
                        seen.add(v[0])
                        values.append(v)
            self.enums[name] = {"flags": True, "type": parts[0]["type"], "values": values}
            for ref in o["params"]:
                fn, _, param = ref.partition(".")
                for a in self.functions.get(fn, {}).get("params", []):
                    if a.get("name") == param:
                        a["consts"] = name

    # ------------------------------------------------------------ structs
    def _structs(self):
        """Struct name -> {field name: enum}, for fields typed with an enum."""
        md = self.md
        franges = md.ranges("TypeDef", "FieldList", "Field")
        self.field_enums = {}
        for i, td in enumerate(md.tables["TypeDef"]):
            if winmd.type_name(md, td["Extends"]) != ("System", "ValueType"):
                continue
            s, e = franges[i]
            m = {}
            for fi in range(s, e):
                f = md.row("Field", fi)
                t = winmd.field_type(md, f["Signature"])
                en = self.attr_string(("Field", fi), "AssociatedEnumAttribute") or self.enum_of(t)
                if en in self.enums:
                    m[f["Name"]] = en
            if m:
                self.field_enums.setdefault(td["Name"], m)


def resolve_record(lib, name):
    """The record type name a typedef chain ends in ("STARTUPINFOW" ->
    "struct _STARTUPINFOW"), or the inline definition holder."""
    seen = set()
    while name in lib.types and name not in seen:
        seen.add(name)
        d = lib.types[name]["def"]
        if "typedef" in d and isinstance(d["typedef"], str):
            name = d["typedef"]
            continue
        return name
    return name if name in lib.types else None


def annotate(lib, meta, log=None):
    used = set()
    nfunc = nparam = 0
    for name, f in lib.funcs.items():
        m = meta.functions.get(name)
        if not m:
            continue
        nfunc += 1
        if m["dll"]:
            f["lib"] = m["dll"]
        if m.get("noreturn"):
            f["noreturn"] = True
        if m.get("lasterror"):
            f["lasterror"] = True
        if "ret_consts" in m:
            f["ret_consts"] = m["ret_consts"]
            used.add(m["ret_consts"])
        if len(m["params"]) == len(f["params"]):
            for p, a in zip(f["params"], m["params"]):
                for k in ("dir", "opt", "consts"):
                    if k in a:
                        p[k] = a[k]
                if "consts" in a:
                    used.add(a["consts"])
                    nparam += 1
    nfield = 0
    for sname, fields in meta.field_enums.items():
        rec = resolve_record(lib, sname)
        if not rec:
            continue
        d = lib.types[rec]["def"]
        if isinstance(d.get("typedef"), dict):
            d = d["typedef"]  # typedef struct { ... } NAME
        body = d.get("struct") or d.get("union")
        if not body:
            continue
        fc = {}
        for fld in body["fields"]:
            if fld[0] in fields:
                fc[fld[0]] = fields[fld[0]]
        if fc:
            body["consts"] = fc
            used.update(fc.values())
            nfield += len(fc)
    for en in sorted(used):
        e = meta.enums[en]
        lib.add_consts(en, {"flags": e["flags"], "type": e["type"], "values": e["values"]})
    sizes = {"signed char": 1, "unsigned char": 1, "short": 2, "unsigned short": 2, "int": 4,
             "unsigned int": 4, "long long": 8, "unsigned long long": 8}
    for t in {meta.enums[n]["type"] for n in used}:
        lib.add_type(t, {"builtin": {"size": sizes[t], "class": "int", "signed": not t.startswith("unsigned")}})
    if log:
        print(f"{lib.platform}-{lib.arch}: win32metadata annotated {nfunc} functions, "
              f"{nparam} parameters and {nfield} struct fields with {len(used)} constant sets", file=log)
