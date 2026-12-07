"""Type library format v2 (docs/types-design.md): the in-memory model the
generators fill and the JSON Lines writer.

A library is one platform and architecture. Every line is one JSON object
that starts with its "kind" and (except the header) "name" keys, the rest
sorted; the first line is the header, the others are sorted by (kind, name):

  {"kind":"header","format":2,"platform":"linux","arch":"x64","pointer":8,"sources":[...]}
  {"kind":"type","name":"STARTUPINFOW","def":D,"header":"processthreadsapi.h"}
  {"kind":"func","name":"CreateFileW","ret":T,"params":[P,...],"variadic":false,
   "header":"fileapi.h","lib":"kernel32.dll"}
  {"kind":"consts","name":"FILE_ACCESS_RIGHTS","flags":true,"type":T,
   "values":[["GENERIC_READ",2147483648],...],"header":"winnt.h"}
  {"kind":"const","name":"O_CREAT","value":64,"header":"fcntl.h"}
  {"kind":"umbrella","name":"windows.h","covers":["fileapi.h",...]}

Type expressions T: a string names a type ("int", "DWORD", "struct stat"),
or an object: {"ptr":T}, {"const":T}, {"array":T,"n":10} (no "n":
incomplete), {"fn":{"ret":T,"params":[T,...],"variadic":b}}, or an inline
definition (records and enums without a tag of their own): {"struct":R} /
{"union":R} / {"enum":E}.

Definitions D (named types): {"builtin":{"size":4,"class":"int"|"fp"|"void",
"signed":b}}, {"typedef":T}, {"struct":R}, {"union":R}, {"enum":E} with
E = {"size":4,"values":[[name,value],...]}, or {"opaque":"struct"} for declared but
undefined records. R = {"size":bytes,"align":bytes,"fields":[F,...]} and
optionally "consts": {field name: constant set}; F = [name, T, bit offset]
or [name, T, bit offset, bit width].

Parameters P: {"name":..., "type":T} plus optional "dir" ("in", "out",
"inout"), "opt": true, "consts": set name. Functions may carry "noreturn",
"lasterror" (sets the thread's last error), "ret_consts" (the return
value's constant set), "format" (index of a printf-style format parameter)
and "cc".

Every named type that a line refers to is defined in the same file.
"""

import json
import os

KIND_ORDER = {"header": 0, "umbrella": 1, "type": 2, "consts": 3, "const": 4, "func": 5}


class Library:
    def __init__(self, platform, arch, pointer, sources):
        self.platform, self.arch, self.pointer = platform, arch, pointer
        self.sources = list(sources)
        self.types = {}      # name -> {"def": D, "header": h}
        self.funcs = {}      # name -> record (without "kind")
        self.consts = {}     # set name -> record
        self.const = {}      # macro name -> record
        self.umbrellas = {}  # umbrella header -> set of covered headers

    # The first definition wins (generators process sources in priority order).
    def add_type(self, name, d, header=None):
        old = self.types.get(name)
        if old is None or ("opaque" in old["def"] and "opaque" not in d):
            self.types[name] = {"def": d, "header": header}
            return True
        return False

    def add_func(self, name, rec):
        if name in self.funcs:
            return False
        self.funcs[name] = rec
        return True

    def add_consts(self, name, rec):
        if name in self.consts:
            return False
        self.consts[name] = rec
        return True

    def add_const(self, name, value, header=None):
        if name in self.const:
            return False
        rec = {"value": value}
        if header:
            rec["header"] = header
        self.const[name] = rec
        return True

    def referenced_names(self):
        """Named types referenced anywhere (to check the file is closed)."""
        out = set()

        def walk(t):
            if isinstance(t, str):
                out.add(t)
            elif isinstance(t, dict):
                for k, v in t.items():
                    if k in ("ptr", "const", "typedef"):
                        walk(v)
                    elif k == "array":
                        walk(v)
                    elif k == "fn":
                        walk(v["ret"])
                        for p in v["params"]:
                            walk(p)
                    elif k in ("struct", "union"):
                        for f in v["fields"]:
                            walk(f[1])
        for t in self.types.values():
            walk(t["def"])
        for f in self.funcs.values():
            walk(f["ret"])
            for p in f["params"]:
                walk(p["type"])
        for c in self.consts.values():
            if "type" in c:
                walk(c["type"])
        return out

    def check(self):
        missing = sorted(n for n in self.referenced_names() if n not in self.types)
        return missing

    def lines(self):
        yield {"kind": "header", "format": 2, "platform": self.platform, "arch": self.arch,
               "pointer": self.pointer, "sources": self.sources}
        for h in sorted(self.umbrellas):
            yield {"kind": "umbrella", "name": h, "covers": sorted(self.umbrellas[h])}
        for n in sorted(self.types):
            t = self.types[n]
            rec = {"kind": "type", "name": n, "def": t["def"]}
            if t["header"]:
                rec["header"] = t["header"]
            yield rec
        for n in sorted(self.consts):
            yield {"kind": "consts", "name": n, **self.consts[n]}
        for n in sorted(self.const):
            yield {"kind": "const", "name": n, **self.const[n]}
        for n in sorted(self.funcs):
            yield {"kind": "func", "name": n, **self.funcs[n]}

    def write(self, path):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        tmp = path + ".tmp"
        with open(tmp, "w", encoding="utf-8", newline="\n") as f:
            for rec in self.lines():
                # "kind" and "name" first (the loader indexes lines by them
                # without parsing), the rest sorted.
                head = {k: rec.pop(k) for k in ("kind", "name") if k in rec}
                body = json.dumps(rec, sort_keys=True, separators=(",", ":"), ensure_ascii=False)
                first = json.dumps(head, separators=(",", ":"), ensure_ascii=False)
                f.write(first[:-1] + ("," + body[1:] if body != "{}" else "}"))
                f.write("\n")
        os.replace(tmp, path)
        return (f"{path}: {len(self.funcs)} functions, {len(self.types)} types, "
                f"{len(self.consts)} constant sets, {len(self.const)} constants, "
                f"{os.path.getsize(path) // 1024} KiB")
