"""A minimal reader of ECMA-335 metadata (.winmd files such as win32metadata's
Windows.Win32.winmd), enough for type libraries: type definitions and
references, fields, methods with their parameters, constants, custom
attribute names, P/Invoke modules and nested types. No dependencies.
"""

import struct

# Coded index kinds: (tag bits, tables in tag order; None for unused tags).
CODED = {
    "TypeDefOrRef": (2, ["TypeDef", "TypeRef", "TypeSpec"]),
    "HasConstant": (2, ["Field", "Param", "Property"]),
    "HasCustomAttribute": (5, ["MethodDef", "Field", "TypeRef", "TypeDef", "Param", "InterfaceImpl",
                               "MemberRef", "Module", "DeclSecurity", "Property", "Event",
                               "StandAloneSig", "ModuleRef", "TypeSpec", "Assembly", "AssemblyRef",
                               "File", "ExportedType", "ManifestResource", "GenericParam",
                               "GenericParamConstraint", "MethodSpec"]),
    "HasFieldMarshal": (1, ["Field", "Param"]),
    "HasDeclSecurity": (2, ["TypeDef", "MethodDef", "Assembly"]),
    "MemberRefParent": (3, ["TypeDef", "TypeRef", "ModuleRef", "MethodDef", "TypeSpec"]),
    "HasSemantics": (1, ["Event", "Property"]),
    "MethodDefOrRef": (1, ["MethodDef", "MemberRef"]),
    "MemberForwarded": (1, ["Field", "MethodDef"]),
    "Implementation": (2, ["File", "AssemblyRef", "ExportedType"]),
    "CustomAttributeType": (3, [None, None, "MethodDef", "MemberRef", None]),
    "ResolutionScope": (2, ["Module", "ModuleRef", "AssemblyRef", "TypeRef"]),
    "TypeOrMethodDef": (1, ["TypeDef", "MethodDef"]),
}

# Table number -> (name, columns). Column kinds: u8/u16/u32, str, guid,
# blob, a table name (simple index) or a coded index kind.
TABLES = {
    0x00: ("Module", [("Generation", "u16"), ("Name", "str"), ("Mvid", "guid"), ("EncId", "guid"),
                      ("EncBaseId", "guid")]),
    0x01: ("TypeRef", [("Scope", "ResolutionScope"), ("Name", "str"), ("Namespace", "str")]),
    0x02: ("TypeDef", [("Flags", "u32"), ("Name", "str"), ("Namespace", "str"),
                       ("Extends", "TypeDefOrRef"), ("FieldList", "Field"), ("MethodList", "MethodDef")]),
    0x03: ("FieldPtr", [("Field", "Field")]),
    0x04: ("Field", [("Flags", "u16"), ("Name", "str"), ("Signature", "blob")]),
    0x05: ("MethodPtr", [("Method", "MethodDef")]),
    0x06: ("MethodDef", [("RVA", "u32"), ("ImplFlags", "u16"), ("Flags", "u16"), ("Name", "str"),
                         ("Signature", "blob"), ("ParamList", "Param")]),
    0x07: ("ParamPtr", [("Param", "Param")]),
    0x08: ("Param", [("Flags", "u16"), ("Sequence", "u16"), ("Name", "str")]),
    0x09: ("InterfaceImpl", [("Class", "TypeDef"), ("Interface", "TypeDefOrRef")]),
    0x0A: ("MemberRef", [("Class", "MemberRefParent"), ("Name", "str"), ("Signature", "blob")]),
    0x0B: ("Constant", [("Type", "u8"), ("Pad", "u8"), ("Parent", "HasConstant"), ("Value", "blob")]),
    0x0C: ("CustomAttribute", [("Parent", "HasCustomAttribute"), ("Type", "CustomAttributeType"),
                               ("Value", "blob")]),
    0x0D: ("FieldMarshal", [("Parent", "HasFieldMarshal"), ("NativeType", "blob")]),
    0x0E: ("DeclSecurity", [("Action", "u16"), ("Parent", "HasDeclSecurity"), ("PermissionSet", "blob")]),
    0x0F: ("ClassLayout", [("PackingSize", "u16"), ("ClassSize", "u32"), ("Parent", "TypeDef")]),
    0x10: ("FieldLayout", [("Offset", "u32"), ("Field", "Field")]),
    0x11: ("StandAloneSig", [("Signature", "blob")]),
    0x12: ("EventMap", [("Parent", "TypeDef"), ("EventList", "Event")]),
    0x13: ("EventPtr", [("Event", "Event")]),
    0x14: ("Event", [("EventFlags", "u16"), ("Name", "str"), ("EventType", "TypeDefOrRef")]),
    0x15: ("PropertyMap", [("Parent", "TypeDef"), ("PropertyList", "Property")]),
    0x16: ("PropertyPtr", [("Property", "Property")]),
    0x17: ("Property", [("Flags", "u16"), ("Name", "str"), ("Type", "blob")]),
    0x18: ("MethodSemantics", [("Semantics", "u16"), ("Method", "MethodDef"),
                               ("Association", "HasSemantics")]),
    0x19: ("MethodImpl", [("Class", "TypeDef"), ("MethodBody", "MethodDefOrRef"),
                          ("MethodDeclaration", "MethodDefOrRef")]),
    0x1A: ("ModuleRef", [("Name", "str")]),
    0x1B: ("TypeSpec", [("Signature", "blob")]),
    0x1C: ("ImplMap", [("MappingFlags", "u16"), ("MemberForwarded", "MemberForwarded"),
                       ("ImportName", "str"), ("ImportScope", "ModuleRef")]),
    0x1D: ("FieldRVA", [("RVA", "u32"), ("Field", "Field")]),
    0x1E: ("EncLog", [("Token", "u32"), ("FuncCode", "u32")]),
    0x1F: ("EncMap", [("Token", "u32")]),
    0x20: ("Assembly", [("HashAlgId", "u32"), ("Major", "u16"), ("Minor", "u16"), ("Build", "u16"),
                        ("Revision", "u16"), ("Flags", "u32"), ("PublicKey", "blob"), ("Name", "str"),
                        ("Culture", "str")]),
    0x21: ("AssemblyProcessor", [("Processor", "u32")]),
    0x22: ("AssemblyOS", [("Platform", "u32"), ("Major", "u32"), ("Minor", "u32")]),
    0x23: ("AssemblyRef", [("Major", "u16"), ("Minor", "u16"), ("Build", "u16"), ("Revision", "u16"),
                           ("Flags", "u32"), ("PublicKeyOrToken", "blob"), ("Name", "str"),
                           ("Culture", "str"), ("HashValue", "blob")]),
    0x24: ("AssemblyRefProcessor", [("Processor", "u32"), ("AssemblyRef", "AssemblyRef")]),
    0x25: ("AssemblyRefOS", [("Platform", "u32"), ("Major", "u32"), ("Minor", "u32"),
                             ("AssemblyRef", "AssemblyRef")]),
    0x26: ("File", [("Flags", "u32"), ("Name", "str"), ("HashValue", "blob")]),
    0x27: ("ExportedType", [("Flags", "u32"), ("TypeDefId", "u32"), ("Name", "str"),
                            ("Namespace", "str"), ("Implementation", "Implementation")]),
    0x28: ("ManifestResource", [("Offset", "u32"), ("Flags", "u32"), ("Name", "str"),
                                ("Implementation", "Implementation")]),
    0x29: ("NestedClass", [("NestedClass", "TypeDef"), ("EnclosingClass", "TypeDef")]),
    0x2A: ("GenericParam", [("Number", "u16"), ("Flags", "u16"), ("Owner", "TypeOrMethodDef"),
                            ("Name", "str")]),
    0x2B: ("MethodSpec", [("Method", "MethodDefOrRef"), ("Instantiation", "blob")]),
    0x2C: ("GenericParamConstraint", [("Owner", "GenericParam"), ("Constraint", "TypeDefOrRef")]),
}
TABLE_IDS = {name: tid for tid, (name, _) in TABLES.items()}

PRIMITIVES = {0x01: "void", 0x02: "bool", 0x03: "char", 0x04: "i8", 0x05: "u8", 0x06: "i16",
              0x07: "u16", 0x08: "i32", 0x09: "u32", 0x0A: "i64", 0x0B: "u64", 0x0C: "f32",
              0x0D: "f64", 0x0E: "string", 0x18: "isize", 0x19: "usize", 0x1C: "object"}

# Param flags (II.23.1.13).
PARAM_IN, PARAM_OUT, PARAM_OPTIONAL = 0x1, 0x2, 0x10


def compressed(data, pos):
    b = data[pos]
    if b & 0x80 == 0:
        return b, pos + 1
    if b & 0xC0 == 0x80:
        return ((b & 0x3F) << 8) | data[pos + 1], pos + 2
    return ((b & 0x1F) << 24) | (data[pos + 1] << 16) | (data[pos + 2] << 8) | data[pos + 3], pos + 4


class Metadata:
    def __init__(self, path):
        data = open(path, "rb").read()
        root = data.find(b"BSJB")
        if root < 0:
            raise ValueError(f"{path}: no metadata root")
        vlen = struct.unpack_from("<I", data, root + 12)[0]
        pos = root + 16 + vlen + 2
        nstreams = struct.unpack_from("<H", data, pos)[0]
        pos += 2
        streams = {}
        for _ in range(nstreams):
            off, size = struct.unpack_from("<II", data, pos)
            pos += 8
            end = data.index(b"\0", pos)
            name = data[pos:end].decode()
            pos = (end + 4) & ~3
            streams[name] = data[root + off: root + off + size]
        self.strings = streams["#Strings"]
        self.blobs = streams["#Blob"]
        self._read_tables(streams.get("#~") or streams["#-"])

    # ------------------------------------------------------------ tables
    def _read_tables(self, t):
        heap = t[6]
        self.str_size = 4 if heap & 1 else 2
        self.guid_size = 4 if heap & 2 else 2
        self.blob_size = 4 if heap & 4 else 2
        valid = struct.unpack_from("<Q", t, 8)[0]
        pos = 24
        self.rows = {}
        for tid in range(64):
            if valid >> tid & 1:
                self.rows[TABLES[tid][0] if tid in TABLES else tid] = struct.unpack_from("<I", t, pos)[0]
                pos += 4
        if heap & 0x40:
            pos += 4
        self.tables = {}
        for tid in range(64):
            if not valid >> tid & 1:
                continue
            name, cols = TABLES[tid]
            kinds = [self._col_size(k) for _, k in cols]
            rows = []
            for _ in range(self.rows[name]):
                row = {}
                for (cname, kind), size in zip(cols, kinds):
                    v = int.from_bytes(t[pos:pos + size], "little")
                    pos += size
                    row[cname] = self._decode(kind, v)
                rows.append(row)
            self.tables[name] = rows

    def _index_size(self, table):
        return 4 if self.rows.get(table, 0) > 0xFFFF else 2

    def _col_size(self, kind):
        if kind in ("u8",):
            return 1
        if kind == "u16":
            return 2
        if kind == "u32":
            return 4
        if kind == "str":
            return self.str_size
        if kind == "guid":
            return self.guid_size
        if kind == "blob":
            return self.blob_size
        if kind in CODED:
            bits, tabs = CODED[kind]
            most = max(self.rows.get(x, 0) for x in tabs if x)
            return 2 if most < (1 << (16 - bits)) else 4
        return self._index_size(kind)

    def _decode(self, kind, v):
        if kind == "str":
            end = self.strings.index(b"\0", v)
            return self.strings[v:end].decode("utf-8", "replace")
        if kind == "blob":
            n, p = compressed(self.blobs, v)
            return self.blobs[p:p + n]
        if kind in CODED:
            bits, tabs = CODED[kind]
            return (tabs[v & ((1 << bits) - 1)], v >> bits)  # (table, 1-based row)
        return v

    def row(self, table, index):
        """1-based row (None for 0 / out of range)."""
        rows = self.tables.get(table, [])
        return rows[index - 1] if 0 < index <= len(rows) else None

    def ranges(self, owner_table, list_col, child_table):
        """For each owner row: the 1-based [start, end) child rows."""
        owners = self.tables.get(owner_table, [])
        total = len(self.tables.get(child_table, [])) + 1
        out = []
        for i, o in enumerate(owners):
            start = o[list_col]
            end = owners[i + 1][list_col] if i + 1 < len(owners) else total
            out.append((start, end))
        return out


def type_name(md, coded):
    """(namespace, name) of a TypeDefOrRef coded index, or None."""
    table, idx = coded
    if table in ("TypeDef", "TypeRef"):
        r = md.row(table, idx)
        return (r["Namespace"], r["Name"]) if r else None
    return None


def parse_type(md, sig, pos):
    """One type of a signature: ("prim", name) | ("ptr", t) | ("named", ns, name)
    | ("array", t, size|None) | ("fnptr",) | ("other",)."""
    b = sig[pos]
    pos += 1
    while b in (0x1F, 0x20):  # custom modifiers
        _, pos = compressed(sig, pos)
        b = sig[pos]
        pos += 1
    if b in PRIMITIVES:
        return ("prim", PRIMITIVES[b]), pos
    if b in (0x0F, 0x10):
        t, pos = parse_type(md, sig, pos)
        return ("ptr", t), pos
    if b in (0x11, 0x12):
        v, pos = compressed(sig, pos)
        tab = ["TypeDef", "TypeRef", "TypeSpec"][v & 3]
        return ("named",) + (type_name(md, (tab, v >> 2)) or ("", "?")), pos
    if b == 0x1D:
        t, pos = parse_type(md, sig, pos)
        return ("array", t, None), pos
    if b == 0x14:
        t, pos = parse_type(md, sig, pos)
        rank, pos = compressed(sig, pos)
        nsizes, pos = compressed(sig, pos)
        sizes = []
        for _ in range(nsizes):
            s, pos = compressed(sig, pos)
            sizes.append(s)
        nlo, pos = compressed(sig, pos)
        for _ in range(nlo):
            _, pos = compressed(sig, pos)
        return ("array", t, sizes[0] if sizes else None), pos
    if b == 0x1B:
        # A method signature follows.
        _, pos = parse_method_sig(md, sig, pos)
        return ("fnptr",), pos
    if b == 0x15:
        t, pos = parse_type(md, sig, pos)
        n, pos = compressed(sig, pos)
        for _ in range(n):
            _, pos = parse_type(md, sig, pos)
        return t, pos
    if b in (0x13, 0x1E):
        _, pos = compressed(sig, pos)
    return ("other",), pos


def parse_method_sig(md, sig, pos=0):
    conv = sig[pos]
    pos += 1
    if conv & 0x10:
        _, pos = compressed(sig, pos)
    n, pos = compressed(sig, pos)
    ret, pos = parse_type(md, sig, pos)
    params = []
    for _ in range(n):
        if sig[pos] == 0x41:  # SENTINEL (varargs)
            pos += 1
        t, pos = parse_type(md, sig, pos)
        params.append(t)
    return (ret, params), pos


def field_type(md, sig):
    # FieldSig: 0x06 then the type.
    t, _ = parse_type(md, sig, 1)
    return t


CONST_FORMATS = {0x02: "<?", 0x03: "<H", 0x04: "<b", 0x05: "<B", 0x06: "<h", 0x07: "<H", 0x08: "<i",
                 0x09: "<I", 0x0A: "<q", 0x0B: "<Q", 0x0C: "<f", 0x0D: "<d"}


def constant_value(row):
    fmt = CONST_FORMATS.get(row["Type"])
    if fmt is None:
        return None
    return struct.unpack_from(fmt, row["Value"])[0]
