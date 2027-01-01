#!/usr/bin/env python3
"""Compile-time reflection and optional runtime descriptor format for Cardinal Lisp.

Two layers:
  1. describe_program(checked) -> JSON-serializable metadata for tooling/stub
     generation (types, fields/offsets, enums, interfaces, functions).
  2. encode_descriptors(checked) -> canonical bounded binary descriptor blob
     (magic "CRDT", version 2) emitted only when a module opts in with
     `(reflect)`. decode_descriptors(data) validates and decodes it.

The binary format is deliberately simple and pointer-free:
  header: "CRDT" u16 version(2) u16 flags u64 schema_hash
          u32 ntypes u32 ninterfaces u32 nfunctions
          flags bit0 = reflect enabled, bit1 = module metadata present
          (schema_hash is FNV-1a64 over the encoded payload after the header)
  string: u32 byte_len + UTF-8 bytes
  type:   u32 id, string name, u8 kind, u32 size, u32 align, kind-specific body
          kind 0=primitive (u8 prim_code)
          kind 1=struct    (u32 nfields; field: string name, u32 type_id, u32 offset)
          kind 2=enum      (u32 nvariants; variant: string name, u8 has_payload, u32 payload_type_id)
          kind 3=vec       (u32 elem_type_id)
  iface:  string name, u64 interface_schema_hash, u32 nops;
          op: string name, u8 flags(bit0 oneway), u32 nparams;
          param: string name, u32 type_id; u32 return_type_id
          interface_schema_hash covers the encoded type section + interface
          name + operations, so referenced type layout/variant changes change
          the interface hash.
  fn:     string name, u8 flags(bit0 extern), u32 nparams; param: string name,
          u32 type_id; u32 return_type_id; extern: string module
  metadata (present when flags bit1 is set, appended after functions):
          u8 has_module; if 1: string module;
          u32 nimports; string imports...; u32 nexports; string exports...
"""

from __future__ import annotations

import json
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
VERSION = 2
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


def fnv1a64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def canonical_json_bytes(obj: Any) -> bytes:
    return json.dumps(obj, sort_keys=True, separators=(",", ":")).encode("utf-8")


def _encode_str(out: bytearray, text: str) -> None:
    b = text.encode("utf-8")
    if len(b) > MAX_STRING:
        raise DescriptorError("descriptor string too long")
    out += len(b).to_bytes(4, "little")
    out += b


def _encode_type_entry(t: Dict[str, Any]) -> bytes:
    out = bytearray()
    out += int(t["id"]).to_bytes(4, "little")
    _encode_str(out, t["name"])
    kind = t["kind"]
    out.append({"prim": 0, "struct": 1, "enum": 2, "vec": 3}[kind])
    out += int(t["size"]).to_bytes(4, "little")
    out += int(t["align"]).to_bytes(4, "little")
    if kind == "prim":
        out.append({"void": 0, "bool": 1, "i8": 2, "i16": 3, "i32": 4,
                    "i64": 5, "u8": 6, "u16": 7, "u32": 8, "u64": 9,
                    "usize": 10, "f32": 11, "f64": 12, "str": 13,
                    "bytes": 14, "never": 15, "cap": 16}[t["prim"]])
    elif kind == "struct":
        out += len(t["fields"]).to_bytes(4, "little")
        for f in t["fields"]:
            _encode_str(out, f["name"])
            out += int(f["type_id"]).to_bytes(4, "little")
            out += int(f["offset"]).to_bytes(4, "little")
    elif kind == "enum":
        out += len(t["variants"]).to_bytes(4, "little")
        for v in t["variants"]:
            _encode_str(out, v["name"])
            out.append(1 if v["has_payload"] else 0)
            out += int(v["payload_type_id"]).to_bytes(4, "little")
    else:
        out += int(t["elem_type_id"]).to_bytes(4, "little")
    return bytes(out)


def _encode_types(desc: Dict[str, Any]) -> bytes:
    out = bytearray()
    for t in desc["types"]:
        out += _encode_type_entry(t)
    return bytes(out)


def _encode_interface_ops(iface: Dict[str, Any]) -> bytes:
    out = bytearray()
    out += len(iface["ops"]).to_bytes(4, "little")
    for op in iface["ops"]:
        _encode_str(out, op["name"])
        out.append(1 if op["oneway"] else 0)
        out += len(op["params"]).to_bytes(4, "little")
        for p in op["params"]:
            _encode_str(out, p["name"])
            out += int(p["type_id"]).to_bytes(4, "little")
        out += int(op["return_type_id"]).to_bytes(4, "little")
    return bytes(out)


def _encode_interface_body(iface: Dict[str, Any], types_bytes: bytes = b"") -> bytes:
    out = bytearray()
    out += types_bytes
    _encode_str(out, iface["name"])
    out += _encode_interface_ops(iface)
    return bytes(out)


def interface_schema_hash(iface: Dict[str, Any], types_bytes: bytes = b"") -> int:
    return fnv1a64(_encode_interface_body(iface, types_bytes))


def _has_metadata(desc: Dict[str, Any]) -> bool:
    return (desc.get("module") is not None or bool(desc.get("imports")) or
            bool(desc.get("exports")))


def _encode_metadata(desc: Dict[str, Any]) -> bytes:
    out = bytearray()
    mod = desc.get("module")
    if mod is None:
        out.append(0)
    else:
        out.append(1)
        _encode_str(out, str(mod))
    for key in ("imports", "exports"):
        entries = desc.get(key, [])
        if len(entries) > MAX_MEMBERS:
            raise DescriptorError(f"too many {key} in descriptor")
        out += len(entries).to_bytes(4, "little")
        for entry in entries:
            _encode_str(out, str(entry))
    return bytes(out)


def _encode_payload(desc: Dict[str, Any]) -> bytes:
    payload = bytearray()
    payload += _encode_types(desc)
    for iface in desc["interfaces"]:
        _encode_str(payload, iface["name"])
        payload += int(iface["schema_hash"] & 0xFFFFFFFFFFFFFFFF).to_bytes(8, "little")
        payload += _encode_interface_ops(iface)
    for fn in desc["functions"]:
        _encode_str(payload, fn["name"])
        payload.append(1 if fn["extern"] else 0)
        payload += len(fn["params"]).to_bytes(4, "little")
        for p in fn["params"]:
            _encode_str(payload, p["name"])
            payload += int(p["type_id"]).to_bytes(4, "little")
        payload += int(fn["return_type_id"]).to_bytes(4, "little")
        if fn["extern"]:
            _encode_str(payload, fn.get("module", ""))
    if _has_metadata(desc):
        payload += _encode_metadata(desc)
    return bytes(payload)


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
            if type_key(types[tid]) != type_key(ty):
                raise DescriptorError("type id hash collision in descriptor")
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
    if len(type_list) > MAX_TYPES:
        raise DescriptorError("too many types in descriptor")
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
            if len(fields) > MAX_MEMBERS:
                raise DescriptorError("too many struct fields in descriptor")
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
            if len(variants) > MAX_MEMBERS:
                raise DescriptorError("too many enum variants in descriptor")
            entry["variants"] = variants
        elif isinstance(ty, VecType):
            entry["kind"] = "vec"
            entry["elem_type_id"] = type_id(ty.elem)
        type_entries[tid] = entry

    if len(checked.interfaces) > MAX_INTERFACES:
        raise DescriptorError("too many interfaces in descriptor")
    types_bytes = _encode_types({"types": [type_entries[tid] for tid, _ in type_list]})
    interfaces = []
    for name in sorted(checked.interfaces):
        iface = checked.interfaces[name]
        if len(iface.ops) > MAX_MEMBERS:
            raise DescriptorError("too many interface operations in descriptor")
        ops = []
        for op in iface.ops:
            if len(op.params) > MAX_MEMBERS:
                raise DescriptorError("too many interface operation params in descriptor")
            ops.append({
                "name": op.name,
                "oneway": op.oneway,
                "params": [
                    {"name": pname, "type_id": type_id(pty)}
                    for pname, pty in op.params
                ],
                "return_type_id": type_id(op.ret),
            })
        entry = {"name": name, "ops": ops}
        entry["schema_hash"] = interface_schema_hash(entry, types_bytes)
        interfaces.append(entry)

    if len(checked.functions) + len(checked.externs) > MAX_FUNCTIONS:
        raise DescriptorError("too many functions in descriptor")
    functions = []
    for name in sorted(checked.functions):
        fn = checked.functions[name]
        if len(fn.params) > MAX_MEMBERS:
            raise DescriptorError("too many function params in descriptor")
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
        if len(fn.params) > MAX_MEMBERS:
            raise DescriptorError("too many function params in descriptor")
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

    desc = {
        "module": checked.module,
        "imports": list(checked.imports),
        "exports": list(checked.exports),
        "reflect_enabled": checked.reflect_enabled,
        "types": [type_entries[tid] for tid, _ in type_list],
        "interfaces": interfaces,
        "functions": functions,
    }
    desc["schema_hash"] = fnv1a64(_encode_payload(desc))
    return desc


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
    payload = _encode_payload(desc)
    out = bytearray()
    out += MAGIC
    _put_u16(out, VERSION)
    flags = (1 if checked.reflect_enabled else 0) | (2 if _has_metadata(desc) else 0)
    _put_u16(out, flags)
    out += int(desc["schema_hash"] & 0xFFFFFFFFFFFFFFFF).to_bytes(8, "little")
    _put_u32(out, len(desc["types"]))
    _put_u32(out, len(desc["interfaces"]))
    _put_u32(out, len(desc["functions"]))
    out += payload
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
    if len(data) < 28 or data[:4] != MAGIC:
        raise DescriptorError("bad descriptor magic")
    r = _Reader(data)
    r.off = 4
    version = r.u16()
    if version != VERSION:
        raise DescriptorError(f"unsupported descriptor version {version}")
    flags = r.u16()
    if flags & ~3:
        raise DescriptorError("unknown descriptor flags")
    r.need(8)
    schema_hash = int.from_bytes(data[r.off:r.off + 8], "little")
    r.off += 8
    ntypes = r.u32()
    ninterfaces = r.u32()
    nfunctions = r.u32()
    if ntypes > MAX_TYPES or ninterfaces > MAX_INTERFACES or nfunctions > MAX_FUNCTIONS:
        raise DescriptorError("descriptor count exceeds bounds")
    payload_start = r.off
    if fnv1a64(data[payload_start:]) != schema_hash:
        raise DescriptorError("descriptor schema hash mismatch")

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
    seen_ifaces: Set[str] = set()
    types_end = r.off
    for _ in range(ninterfaces):
        iface_start = r.off
        iname = r.string()
        name_end = r.off
        r.need(8)
        ischema = int.from_bytes(data[r.off:r.off + 8], "little")
        r.off += 8
        ops_start = r.off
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
        ops_end = r.off
        hashed = (data[payload_start:types_end] +
                  data[iface_start:name_end] +
                  data[ops_start:ops_end])
        if fnv1a64(hashed) != ischema:
            raise DescriptorError("interface schema hash mismatch")
        if iname in seen_ifaces:
            raise DescriptorError("duplicate interface name in descriptor")
        seen_ifaces.add(iname)
        ientry = {"name": iname, "ops": ops, "schema_hash": ischema}
        interfaces.append(ientry)

    functions: List[Dict[str, Any]] = []
    seen_funcs: Set[str] = set()
    for _ in range(nfunctions):
        fname = r.string()
        if fname in seen_funcs:
            raise DescriptorError("duplicate function name in descriptor")
        seen_funcs.add(fname)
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

    module = None
    imports: List[str] = []
    exports: List[str] = []
    if flags & 2:
        has_module = r.u8()
        if has_module not in (0, 1):
            raise DescriptorError("invalid descriptor has_module flag")
        if has_module:
            module = r.string()
        for target in (imports, exports):
            count = r.u32()
            if count > MAX_MEMBERS:
                raise DescriptorError("too many module metadata entries")
            for _ in range(count):
                target.append(r.string())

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
        "module": module,
        "imports": imports,
        "exports": exports,
        "reflect_enabled": bool(flags & 1),
        "schema_hash": schema_hash,
        "types": types,
        "interfaces": interfaces,
        "functions": functions,
    }


def schema_compatible(desc_a: Dict[str, Any], desc_b: Dict[str, Any]) -> bool:
    return desc_a.get("schema_hash") == desc_b.get("schema_hash")


def interface_schema_hash_from_desc(desc: Dict[str, Any], name: str) -> Optional[int]:
    for iface in desc.get("interfaces", []):
        if iface.get("name") == name:
            return iface.get("schema_hash")
    return None


def interface_compatible(desc_a: Dict[str, Any], desc_b: Dict[str, Any], name: str) -> bool:
    ha = interface_schema_hash_from_desc(desc_a, name)
    hb = interface_schema_hash_from_desc(desc_b, name)
    return ha is not None and ha == hb
