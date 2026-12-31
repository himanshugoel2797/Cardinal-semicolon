#!/usr/bin/env python3
"""Compile-time reflection and optional runtime descriptor format for Cardinal Lisp.

Two layers:
  1. describe_program(checked) -> JSON-serializable metadata for tooling/stub
     generation (types, fields/offsets, enums, interfaces, functions).
  2. encode_descriptors(checked) -> canonical bounded binary descriptor blob
     (magic "CRDT", version 1) emitted only when a module opts in with
     `(reflect)`. decode_descriptors(data) validates and decodes it.

The binary format is deliberately simple and pointer-free:
  header: "CRDT" u16 version u16 flags u32 ntypes u32 ninterfaces u32 nfunctions
  string: u32 byte_len + UTF-8 bytes
  type:   u32 id, string name, u8 kind, u32 size, u32 align, kind-specific body
          kind 0=primitive (u8 prim_code)
          kind 1=struct    (u32 nfields; field: string name, u32 type_id, u32 offset)
          kind 2=enum      (u32 nvariants; variant: string name, u8 has_payload, u32 payload_type_id)
          kind 3=vec       (u32 elem_type_id)
  iface:  string name, u32 nops; op: string name, u8 flags(bit0 oneway),
          u32 nparams; param: string name, u32 type_id; u32 return_type_id
  fn:     string name, u8 flags(bit0 extern), u32 nparams; param: string name,
          u32 type_id; u32 return_type_id
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Set, Tuple

from interpreter import (
    CheckedProgram,
    PrimType,
    StructType,
    EnumType,
    VecType,
    Type,
    FnDef,
    ExternDef,
    InterfaceDef,
    PRIM_TYPES,
    VOID,
    BOOL,
    I8,
    I16,
    I32,
    I64,
    U8,
    U16,
    U32,
    U64,
    USIZE,
    F32,
    F64,
    STR,
    BYTES,
    CAP,
    NEVER,
    int_bits,
    SIGNED_INT_TYPES,
)

MAGIC = b"CRDT"
VERSION = 1
MAX_TYPES = 4096
MAX_INTERFACES = 1024
MAX_FUNCTIONS = 4096
MAX_MEMBERS = 4096
MAX_STRING = 4096


class DescriptorError(Exception):
    pass


def fnv1a32(text: str) -> int:
    h = 0x811C9DC5
    for b in text.encode("utf-8"):
        h ^= b
        h = (h * 0x01000193) & 0xFFFFFFFF
    if h == 0:
        h = 1
    return h


def type_key(ty: Type) -> str:
    if isinstance(ty, PrimType):
        return ty.name
    if isinstance(ty, StructType):
        return f"struct:{ty.name}"
    if isinstance(ty, EnumType):
        return f"enum:{ty.name}"
    if isinstance(ty, VecType):
        return f"vec:{type_key(ty.elem)}"
    raise DescriptorError(f"unsupported type in descriptor: {ty!r}")


def type_id(ty: Type) -> int:
    return fnv1a32(type_key(ty))


def align_up(v: int, a: int) -> int:
    if a <= 1:
        return v
    return (v + a - 1) & ~(a - 1)


PRIM_LAYOUT: Dict[str, Tuple[int, int]] = {
    "void": (0, 1),
    "bool": (1, 1),
    "i8": (1, 1), "u8": (1, 1),
    "i16": (2, 2), "u16": (2, 2),
    "i32": (4, 4), "u32": (4, 4),
    "i64": (8, 8), "u64": (8, 8), "usize": (8, 8),
    "f32": (4, 4), "f64": (8, 8),
    # Dynamic/opaque runtime types are represented as 8-byte handles.
    "str": (8, 8), "bytes": (8, 8), "cap": (8, 8), "never": (0, 1),
}


def type_layout(ty: Type, checked: CheckedProgram,
                visiting: Optional[Set[str]] = None) -> Tuple[int, int]:
    if isinstance(ty, PrimType):
        return PRIM_LAYOUT.get(ty.name, (0, 1))
    if isinstance(ty, VecType):
        type_layout(ty.elem, checked, visiting)
        return (8, 8)
    if isinstance(ty, StructType):
        visiting = visiting or set()
        if ty.name in visiting:
            raise DescriptorError(f"recursive by-value struct '{ty.name}' cannot be described")
        visiting.add(ty.name)
        try:
            sdef = checked.structs[ty.name]
            off = 0
            max_align = 1
            for f in sdef.fields:
                fsize, falign = type_layout(f.ty, checked, visiting)
                off = align_up(off, falign)
                off += fsize
                if falign > max_align:
                    max_align = falign
            return (align_up(off, max_align), max_align)
        finally:
            visiting.remove(ty.name)
    if isinstance(ty, EnumType):
        visiting = visiting or set()
        if ty.name in visiting:
            raise DescriptorError(f"recursive by-value enum '{ty.name}' cannot be described")
        visiting.add(ty.name)
        try:
            edef = checked.enums[ty.name]
            max_payload_size = 0
            max_align = 4  # u32 tag
            for v in edef.variants:
                if v.payload is not None:
                    psize, palign = type_layout(v.payload, checked, visiting)
                    if psize > max_payload_size:
                        max_payload_size = psize
                    if palign > max_align:
                        max_align = palign
            payload_off = align_up(4, max_align)
            return (align_up(payload_off + max_payload_size, max_align), max_align)
        finally:
            visiting.remove(ty.name)
    raise DescriptorError(f"unsupported type in layout: {ty!r}")


def collect_types(checked: CheckedProgram) -> List[Tuple[int, Type]]:
    types: Dict[int, Type] = {}

    def add(ty: Type) -> None:
        if ty is None:
            return
        tid = type_id(ty)
        if tid in types:
            return
        types[tid] = ty
        if isinstance(ty, VecType):
            add(ty.elem)
        elif isinstance(ty, StructType):
            for f in checked.structs[ty.name].fields:
                add(f.ty)
        elif isinstance(ty, EnumType):
            for v in checked.enums[ty.name].variants:
                if v.payload is not None:
                    add(v.payload)

    for ty in PRIM_TYPES.values():
        add(ty)
    add(VOID)
    add(NEVER)
    for ty in checked.type_names.values():
        add(ty)
    for fn in checked.functions.values():
        for _, pty in fn.params:
            add(pty)
        add(fn.ret)
    for fn in checked.externs.values():
        for _, pty in fn.params:
            add(pty)
        add(fn.ret)
    for iface in checked.interfaces.values():
        for op in iface.ops:
            for _, pty in op.params:
                add(pty)
            add(op.ret)
    return sorted(types.items(), key=lambda kv: (type_key(kv[1]), kv[0]))


def build_description(checked: CheckedProgram) -> Dict[str, Any]:
    type_entries: Dict[int, Dict[str, Any]] = {}
    type_list = collect_types(checked)
    for tid, ty in type_list:
        size, align = type_layout(ty, checked)
        entry: Dict[str, Any] = {
            "id": tid,
            "name": type_key(ty),
            "size": size,
            "align": align,
        }
        if isinstance(ty, PrimType):
            entry["kind"] = "prim"
            entry["prim"] = ty.name
        elif isinstance(ty, StructType):
            entry["kind"] = "struct"
            sdef = checked.structs[ty.name]
            fields = []
            off = 0
            for f in sdef.fields:
                fsize, falign = type_layout(f.ty, checked)
                off = align_up(off, falign)
                fields.append({
                    "name": f.name,
                    "type_id": type_id(f.ty),
                    "offset": off,
                })
                off += fsize
            entry["fields"] = fields
        elif isinstance(ty, EnumType):
            entry["kind"] = "enum"
            edef = checked.enums[ty.name]
            variants = []
            for v in edef.variants:
                variants.append({
                    "name": v.name,
                    "has_payload": v.payload is not None,
                    "payload_type_id": type_id(v.payload) if v.payload is not None else 0,
                })
            entry["variants"] = variants
        elif isinstance(ty, VecType):
            entry["kind"] = "vec"
            entry["elem_type_id"] = type_id(ty.elem)
        type_entries[tid] = entry

    interfaces = []
    for name in sorted(checked.interfaces):
        iface = checked.interfaces[name]
        ops = []
        for op in iface.ops:
            ops.append({
                "name": op.name,
                "oneway": op.oneway,
                "params": [
                    {"name": pname, "type_id": type_id(pty)}
                    for pname, pty in op.params
                ],
                "return_type_id": type_id(op.ret),
            })
        interfaces.append({"name": name, "ops": ops})

    functions = []
    for name in sorted(checked.functions):
        fn = checked.functions[name]
        functions.append({
            "name": name,
            "extern": False,
            "params": [
                {"name": pname, "type_id": type_id(pty)}
                for pname, pty in fn.params
            ],
            "return_type_id": type_id(fn.ret),
        })
    for name in sorted(checked.externs):
        fn = checked.externs[name]
        functions.append({
            "name": name,
            "extern": True,
            "module": fn.module,
            "params": [
                {"name": pname, "type_id": type_id(pty)}
                for pname, pty in fn.params
            ],
            "return_type_id": type_id(fn.ret),
        })
    functions.sort(key=lambda x: (x["name"], x["extern"]))

    return {
        "module": checked.module,
        "imports": list(checked.imports),
        "exports": list(checked.exports),
        "reflect_enabled": checked.reflect_enabled,
        "types": [type_entries[tid] for tid, _ in type_list],
        "interfaces": interfaces,
        "functions": functions,
    }


def describe_program(checked: CheckedProgram) -> Dict[str, Any]:
    return build_description(checked)


# ---------------------------------------------------------------------------
# Binary encoder
# ---------------------------------------------------------------------------


def _put_u8(out: bytearray, v: int) -> None:
    out.append(v & 0xFF)


def _put_u16(out: bytearray, v: int) -> None:
    out += int(v & 0xFFFF).to_bytes(2, "little")


def _put_u32(out: bytearray, v: int) -> None:
    out += int(v & 0xFFFFFFFF).to_bytes(4, "little")


def _put_str(out: bytearray, s: str) -> None:
    b = s.encode("utf-8")
    if len(b) > MAX_STRING:
        raise DescriptorError("descriptor string too long")
    _put_u32(out, len(b))
    out += b


def encode_descriptors(checked: CheckedProgram) -> bytes:
    desc = build_description(checked)
    out = bytearray()
    out += MAGIC
    _put_u16(out, VERSION)
    _put_u16(out, 1 if checked.reflect_enabled else 0)
    _put_u32(out, len(desc["types"]))
    _put_u32(out, len(desc["interfaces"]))
    _put_u32(out, len(desc["functions"]))

    for t in desc["types"]:
        _put_u32(out, t["id"])
        _put_str(out, t["name"])
        kind = t["kind"]
        _put_u8(out, {"prim": 0, "struct": 1, "enum": 2, "vec": 3}[kind])
        _put_u32(out, t["size"])
        _put_u32(out, t["align"])
        if kind == "prim":
            _put_u8(out, {"void": 0, "bool": 1, "i8": 2, "i16": 3, "i32": 4,
                          "i64": 5, "u8": 6, "u16": 7, "u32": 8, "u64": 9,
                          "usize": 10, "f32": 11, "f64": 12, "str": 13,
                          "bytes": 14, "never": 15, "cap": 16}[t["prim"]])
        elif kind == "struct":
            _put_u32(out, len(t["fields"]))
            for f in t["fields"]:
                _put_str(out, f["name"])
                _put_u32(out, f["type_id"])
                _put_u32(out, f["offset"])
        elif kind == "enum":
            _put_u32(out, len(t["variants"]))
            for v in t["variants"]:
                _put_str(out, v["name"])
                _put_u8(out, 1 if v["has_payload"] else 0)
                _put_u32(out, v["payload_type_id"])
        else:
            _put_u32(out, t["elem_type_id"])

    for iface in desc["interfaces"]:
        _put_str(out, iface["name"])
        _put_u32(out, len(iface["ops"]))
        for op in iface["ops"]:
            _put_str(out, op["name"])
            _put_u8(out, 1 if op["oneway"] else 0)
            _put_u32(out, len(op["params"]))
            for p in op["params"]:
                _put_str(out, p["name"])
                _put_u32(out, p["type_id"])
            _put_u32(out, op["return_type_id"])

    for fn in desc["functions"]:
        _put_str(out, fn["name"])
        _put_u8(out, 1 if fn["extern"] else 0)
        _put_u32(out, len(fn["params"]))
        for p in fn["params"]:
            _put_str(out, p["name"])
            _put_u32(out, p["type_id"])
        _put_u32(out, fn["return_type_id"])
        if fn["extern"]:
            _put_str(out, fn.get("module", ""))
    return bytes(out)


# ---------------------------------------------------------------------------
# Binary decoder/validator
# ---------------------------------------------------------------------------


class _Reader:
    def __init__(self, data: bytes):
        self.data = data
        self.off = 0

    def need(self, n: int) -> None:
        if n < 0 or self.off + n > len(self.data):
            raise DescriptorError("truncated descriptor blob")

    def u8(self) -> int:
        self.need(1)
        v = self.data[self.off]
        self.off += 1
        return v

    def u16(self) -> int:
        self.need(2)
        v = int.from_bytes(self.data[self.off:self.off + 2], "little")
        self.off += 2
        return v

    def u32(self) -> int:
        self.need(4)
        v = int.from_bytes(self.data[self.off:self.off + 4], "little")
        self.off += 4
        return v

    def string(self) -> str:
        n = self.u32()
        if n > MAX_STRING:
            raise DescriptorError("descriptor string too long")
        self.need(n)
        b = self.data[self.off:self.off + n]
        self.off += n
        try:
            return b.decode("utf-8")
        except UnicodeDecodeError:
            raise DescriptorError("invalid UTF-8 in descriptor string")

    def bytes(self) -> bytes:
        return self.data[self.off:]


def decode_descriptors(data: bytes) -> Dict[str, Any]:
    r = _Reader(data)
    if len(data) < 20 or data[:4] != MAGIC:
        raise DescriptorError("bad descriptor magic")
    r.off = 4
    version = r.u16()
    if version != VERSION:
        raise DescriptorError(f"unsupported descriptor version {version}")
    flags = r.u16()
    ntypes = r.u32()
    ninterfaces = r.u32()
    nfunctions = r.u32()
    if ntypes > MAX_TYPES or ninterfaces > MAX_INTERFACES or nfunctions > MAX_FUNCTIONS:
        raise DescriptorError("descriptor count exceeds bounds")

    types: List[Dict[str, Any]] = []
    type_ids: Set[int] = set()
    for _ in range(ntypes):
        tid = r.u32()
        if tid == 0 or tid in type_ids:
            raise DescriptorError("invalid or duplicate type id")
        type_ids.add(tid)
        name = r.string()
        kind_code = r.u8()
        size = r.u32()
        align = r.u32()
        if kind_code == 0:
            prim_code = r.u8()
            if prim_code > 16:
                raise DescriptorError("invalid primitive type code")
            types.append({"id": tid, "name": name, "kind": "prim",
                          "prim": ["void", "bool", "i8", "i16", "i32", "i64",
                                   "u8", "u16", "u32", "u64", "usize", "f32",
                                   "f64", "str", "bytes", "never", "cap"][prim_code],
                          "size": size, "align": align})
        elif kind_code == 1:
            nfields = r.u32()
            if nfields > MAX_MEMBERS:
                raise DescriptorError("too many struct fields")
            fields = []
            for _ in range(nfields):
                fields.append({"name": r.string(), "type_id": r.u32(), "offset": r.u32()})
            types.append({"id": tid, "name": name, "kind": "struct",
                          "size": size, "align": align, "fields": fields})
        elif kind_code == 2:
            nvariants = r.u32()
            if nvariants > MAX_MEMBERS:
                raise DescriptorError("too many enum variants")
            variants = []
            for _ in range(nvariants):
                vname = r.string()
                has_payload = r.u8()
                if has_payload not in (0, 1):
                    raise DescriptorError("invalid enum has_payload flag")
                variants.append({"name": vname, "has_payload": bool(has_payload),
                                 "payload_type_id": r.u32()})
            types.append({"id": tid, "name": name, "kind": "enum",
                          "size": size, "align": align, "variants": variants})
        elif kind_code == 3:
            types.append({"id": tid, "name": name, "kind": "vec",
                          "size": size, "align": align, "elem_type_id": r.u32()})
        else:
            raise DescriptorError("unknown type kind")

    interfaces: List[Dict[str, Any]] = []
    for _ in range(ninterfaces):
        iname = r.string()
        nops = r.u32()
        if nops > MAX_MEMBERS:
            raise DescriptorError("too many interface operations")
        ops = []
        for _ in range(nops):
            oname = r.string()
            oflags = r.u8()
            if oflags & ~1:
                raise DescriptorError("unknown interface op flags")
            nparams = r.u32()
            if nparams > MAX_MEMBERS:
                raise DescriptorError("too many interface op params")
            params = []
            for _ in range(nparams):
                params.append({"name": r.string(), "type_id": r.u32()})
            ops.append({"name": oname, "oneway": bool(oflags & 1),
                        "params": params, "return_type_id": r.u32()})
        interfaces.append({"name": iname, "ops": ops})

    functions: List[Dict[str, Any]] = []
    for _ in range(nfunctions):
        fname = r.string()
        fflags = r.u8()
        if fflags & ~1:
            raise DescriptorError("unknown function flags")
        nparams = r.u32()
        if nparams > MAX_MEMBERS:
            raise DescriptorError("too many function params")
        params = []
        for _ in range(nparams):
            params.append({"name": r.string(), "type_id": r.u32()})
        ret = r.u32()
        fn = {"name": fname, "extern": bool(fflags & 1), "params": params,
              "return_type_id": ret}
        if fflags & 1:
            fn["module"] = r.string()
        functions.append(fn)

    if r.off != len(data):
        raise DescriptorError("trailing bytes in descriptor blob")

    # Cross-reference validation: every type id referenced must be declared.
    for t in types:
        if t["kind"] == "struct":
            for f in t["fields"]:
                if f["type_id"] not in type_ids:
                    raise DescriptorError("struct field references unknown type id")
        elif t["kind"] == "enum":
            for v in t["variants"]:
                if v["has_payload"] and v["payload_type_id"] not in type_ids:
                    raise DescriptorError("enum variant references unknown type id")
        elif t["kind"] == "vec":
            if t["elem_type_id"] not in type_ids:
                raise DescriptorError("vec references unknown type id")
    for iface in interfaces:
        for op in iface["ops"]:
            for p in op["params"]:
                if p["type_id"] not in type_ids:
                    raise DescriptorError("interface param references unknown type id")
            if op["return_type_id"] not in type_ids:
                raise DescriptorError("interface return references unknown type id")
    for fn in functions:
        for p in fn["params"]:
            if p["type_id"] not in type_ids:
                raise DescriptorError("function param references unknown type id")
        if fn["return_type_id"] not in type_ids:
            raise DescriptorError("function return references unknown type id")

    return {
        "module": None,
        "imports": [],
        "exports": [],
        "reflect_enabled": bool(flags & 1),
        "types": types,
        "interfaces": interfaces,
        "functions": functions,
    }
