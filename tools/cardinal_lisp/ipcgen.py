#!/usr/bin/env python3
"""Generate typed Cardinal Lisp IPC client/server stubs from interfaces.

Input: a type-checked Cardinal Lisp program containing `interface` declarations
and the types they reference. Output: Cardinal Lisp source to append to the
module:

  * typed client stubs: `(Interface-op endpoint-cap args...) -> ret`
  * typed server handlers: `(Interface-op-server req-bytes) -> reply-bytes`
  * a dispatcher: `(Interface-dispatch op req-bytes) -> reply-bytes`
  * wire codecs for primitives, structs, enums, bytes, str, and (vec T)
  * exact-size checks for fixed-size messages and max-size + cursor-end checks
    for dynamic messages, with pre-encode encoded-size estimation (checked u64)
    so oversized dynamic requests/replies trap before buffers are built
  * recursive capability validation via `ipc-cap-valid`

Wire format:
  * little-endian integers, f32/f64 IEEE bits, bool = 0/1 byte, cap = u64
  * struct: fields in declaration order, no padding
  * enum: fixed-payload enums use u32 tag + fixed zero-padded payload area;
    enums with any dynamic payload variant use u32 tag + unpadded payload
    (encoded/decoded per variant, with checked size prechecks)
  * bytes/str: u32 byte length + raw bytes (str encoded as UTF-8)
  * (vec T): u32 element count + encoded elements
  * messages have no trailing bytes; dynamic messages are bounded by max_wire

Transport imports expected from the host:
  (extern "cardinal" ipc-call [endpoint cap op u32 req bytes] -> bytes)
  (extern "cardinal" ipc-call-oneway [endpoint cap op u32 req bytes] -> void)
  (extern "cardinal" ipc-cap-valid [c cap] -> bool)

Usage:
  python3 tools/cardinal_lisp/ipcgen.py file.cardl [-o out.cardl]
      [--interface Name ...] [--max-wire 65536]
"""

from __future__ import annotations

import re
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Set, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parent))
from interpreter import (  # noqa: E402
    Program,
    CheckedProgram,
    Type,
    PrimType,
    StructType,
    EnumType,
    VecType,
    InterfaceDef,
    InterfaceOpDef,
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
)

DEFAULT_MAX_WIRE = 65536


class IPCGenError(Exception):
    pass


def sanitize(name: str) -> str:
    out = re.sub(r"[^A-Za-z0-9_-]", "_", name)
    if not out or out[0].isdigit():
        out = "_" + out
    return out


PRIM_SUFFIX = {
    "bool": "bool",
    "i8": "i8", "u8": "u8",
    "i16": "i16", "u16": "u16",
    "i32": "i32", "u32": "u32",
    "i64": "i64", "u64": "u64",
    "usize": "usize",
    "f32": "f32", "f64": "f64",
    "cap": "cap",
}

PRIM_WIRE_SIZE = {
    "void": 0, "bool": 1,
    "i8": 1, "u8": 1,
    "i16": 2, "u16": 2,
    "i32": 4, "u32": 4,
    "i64": 8, "u64": 8, "usize": 8,
    "f32": 4, "f64": 8,
    "cap": 8,
}


def type_key(ty: Type) -> str:
    if isinstance(ty, PrimType):
        return ty.name
    if isinstance(ty, StructType):
        return "s_" + sanitize(ty.name)
    if isinstance(ty, EnumType):
        return "e_" + sanitize(ty.name)
    if isinstance(ty, VecType):
        return "v_" + type_key(ty.elem)
    raise IPCGenError(f"unsupported type: {ty!r}")


def type_lisp_name(ty: Type) -> str:
    if isinstance(ty, PrimType):
        return ty.name
    if isinstance(ty, (StructType, EnumType)):
        return ty.name
    if isinstance(ty, VecType):
        return f"(vec {type_lisp_name(ty.elem)})"
    raise IPCGenError(f"unsupported type: {ty!r}")


def fresh_name(base: str, forbidden: Set[str]) -> str:
    name = base
    while name in forbidden:
        name += "_"
    return name


def wire_type_zero_size(ty: Type, checked: CheckedProgram,
                        visiting: Optional[Set[str]] = None) -> bool:
    if isinstance(ty, PrimType):
        return ty.name == "void"
    if isinstance(ty, VecType):
        return False
    if isinstance(ty, EnumType):
        return False
    if isinstance(ty, StructType):
        visiting = visiting or set()
        if ty.name in visiting:
            return False
        visiting.add(ty.name)
        try:
            sdef = checked.structs[ty.name]
            if not sdef.fields:
                return True
            return all(wire_type_zero_size(f.ty, checked, visiting)
                       for f in sdef.fields)
        finally:
            visiting.remove(ty.name)
    return False


def wire_size(ty: Type, checked: CheckedProgram,
              visiting: Optional[Set[str]] = None) -> Optional[int]:
    if isinstance(ty, PrimType):
        if ty.name in ("bytes", "str"):
            return None
        if ty.name == "never":
            raise IPCGenError("never is not a valid IPC wire type")
        if ty.name not in PRIM_WIRE_SIZE:
            raise IPCGenError(f"type '{ty.name}' is not supported in IPC stubs")
        return PRIM_WIRE_SIZE[ty.name]
    if isinstance(ty, VecType):
        if wire_type_zero_size(ty.elem, checked):
            raise IPCGenError("zero-size element type in (vec T) is not supported in IPC stubs")
        return None
    if isinstance(ty, StructType):
        visiting = visiting or set()
        if ty.name in visiting:
            raise IPCGenError(f"recursive by-value struct '{ty.name}' not supported in IPC stubs")
        visiting.add(ty.name)
        try:
            total = 0
            dynamic = False
            for f in checked.structs[ty.name].fields:
                sz = wire_size(f.ty, checked, visiting)
                if sz is None:
                    dynamic = True
                elif not dynamic:
                    total += sz
                else:
                    total += sz
            return None if dynamic else total
        finally:
            visiting.remove(ty.name)
    if isinstance(ty, EnumType):
        visiting = visiting or set()
        if ty.name in visiting:
            raise IPCGenError(f"recursive by-value enum '{ty.name}' not supported in IPC stubs")
        visiting.add(ty.name)
        try:
            max_payload = 0
            dynamic = False
            for v in checked.enums[ty.name].variants:
                if v.payload is not None:
                    sz = wire_size(v.payload, checked, visiting)
                    if sz is None:
                        dynamic = True
                    elif sz > max_payload:
                        max_payload = sz
            # Fixed-payload enums use the compact tag + padded payload area.
            # If any variant has a dynamic payload, the whole enum uses the
            # variable tag + unpadded payload encoding (see emit_type_codec).
            return None if dynamic else 4 + max_payload
        finally:
            visiting.remove(ty.name)
    raise IPCGenError(f"unsupported type in IPC stub: {ty!r}")


class StubGenerator:
    def __init__(self, checked: CheckedProgram,
                 interface_names: Optional[Sequence[str]] = None,
                 max_wire: int = DEFAULT_MAX_WIRE):
        self.checked = checked
        if max_wire < 0 or max_wire > 0xFFFFFFFFFFFFFFFF:
            raise IPCGenError("max_wire must fit in u64")
        self.max_wire = max_wire
        if interface_names is None:
            self.ifaces = [checked.interfaces[n] for n in sorted(checked.interfaces)]
        else:
            self.ifaces = []
            for n in interface_names:
                if n not in checked.interfaces:
                    raise IPCGenError(f"unknown interface '{n}'")
                self.ifaces.append(checked.interfaces[n])
        if not self.ifaces:
            raise IPCGenError("no interfaces to generate")
        self.lines: List[str] = []

    def emit(self, line: str = "") -> None:
        self.lines.append(line)

    def encode_expr(self, ty: Type, buf: str, expr: str) -> str:
        if isinstance(ty, PrimType):
            if ty == VOID:
                return "(do)"
            if ty == BYTES:
                return f"(cardinal-wire-encode-bytes {buf} {expr})"
            if ty == STR:
                return f"(cardinal-wire-encode-str {buf} {expr})"
            if ty.name not in PRIM_SUFFIX:
                raise IPCGenError(f"type '{ty.name}' not supported in IPC stubs")
            return f"(cardinal-wire-put-{PRIM_SUFFIX[ty.name]} {buf} {expr})"
        if isinstance(ty, (StructType, EnumType, VecType)):
            return f"(cardinal-wire-encode-{type_key(ty)} {buf} {expr})"
        raise IPCGenError(f"unsupported type in IPC stub: {ty!r}")

    def decode_expr(self, ty: Type, cursor: str) -> str:
        if isinstance(ty, PrimType):
            if ty == VOID:
                return "(do)"
            if ty == BYTES:
                return f"(cardinal-wire-decode-bytes {cursor})"
            if ty == STR:
                return f"(cardinal-wire-decode-str {cursor})"
            if ty.name not in PRIM_SUFFIX:
                raise IPCGenError(f"type '{ty.name}' not supported in IPC stubs")
            return f"(cardinal-wire-decode-{PRIM_SUFFIX[ty.name]} {cursor})"
        if isinstance(ty, (StructType, EnumType, VecType)):
            return f"(cardinal-wire-decode-{type_key(ty)} {cursor})"
        raise IPCGenError(f"unsupported type in IPC stub: {ty!r}")

    def validate_expr(self, ty: Type, expr: str) -> str:
        if isinstance(ty, PrimType):
            if ty == CAP:
                return f"(cardinal-wire-validate-cap {expr})"
            return "(do)"
        if isinstance(ty, StructType):
            return f"(cardinal-wire-validate-s_{sanitize(ty.name)} {expr})"
        if isinstance(ty, EnumType):
            return f"(cardinal-wire-validate-e_{sanitize(ty.name)} {expr})"
        if isinstance(ty, VecType):
            return f"(cardinal-wire-validate-{type_key(ty)} {expr})"
        raise IPCGenError(f"unsupported type in IPC stub: {ty!r}")

    def size_expr(self, ty: Type, expr: str, max_expr: str) -> str:
        if isinstance(ty, PrimType):
            if ty == VOID:
                return "0"
            if ty == BYTES:
                return f"(cardinal-wire-size-bytes {expr} {max_expr})"
            if ty == STR:
                return f"(cardinal-wire-size-str {expr} {max_expr})"
            sz = wire_size(ty, self.checked)
            if sz is None:
                raise IPCGenError(f"type '{ty.name}' has no encoded size")
            return str(sz)
        if isinstance(ty, StructType):
            sz = wire_size(ty, self.checked)
            if sz is None:
                return f"(cardinal-wire-size-{type_key(ty)} {expr} {max_expr})"
            return str(sz)
        if isinstance(ty, EnumType):
            sz = wire_size(ty, self.checked)
            if sz is None:
                return f"(cardinal-wire-size-{type_key(ty)} {expr} {max_expr})"
            return str(sz)
        if isinstance(ty, VecType):
            return f"(cardinal-wire-size-{type_key(ty)} {expr} {max_expr})"
        raise IPCGenError(f"unsupported type in IPC stub: {ty!r}")

    def collect_types(self) -> List[Type]:
        seen: Dict[str, Type] = {}

        def add(ty: Type) -> None:
            if isinstance(ty, PrimType):
                if ty.name in ("never", "void"):
                    return
                return
            if isinstance(ty, VecType):
                add(ty.elem)
            key = type_key(ty)
            if key in seen:
                return
            seen[key] = ty
            if isinstance(ty, StructType):
                for f in self.checked.structs[ty.name].fields:
                    add(f.ty)
            elif isinstance(ty, EnumType):
                for v in self.checked.enums[ty.name].variants:
                    if v.payload is not None:
                        add(v.payload)

        for iface in self.ifaces:
            for op in iface.ops:
                for _, pty in op.params:
                    add(pty)
                add(op.ret)
        return sorted(seen.values(), key=lambda t: type_key(t))

    def generate(self) -> str:
        user_names = set(self.checked.functions) | set(self.checked.externs) | \
            set(self.checked.interfaces) | set(self.checked.type_names) | set(PRIM_TYPES)
        for n in user_names:
            if n.startswith(("cardinal-wire-", "cardinal_wire_")) or n == "CardinalWireCursor":
                raise IPCGenError(f"name '{n}' is reserved for generated IPC helpers")
        for ext in ("ipc-call", "ipc-call-oneway", "ipc-cap-valid"):
            if ext in self.checked.functions:
                raise IPCGenError(f"user function '{ext}' collides with generated IPC transport import")
        generated_names = set()
        for iface in self.ifaces:
            if not iface.ops:
                raise IPCGenError(f"interface '{iface.name}' has no operations")
            ipfx = sanitize(iface.name)
            disp = f"{ipfx}-dispatch"
            if disp in self.checked.functions or disp in self.checked.externs or disp in generated_names:
                raise IPCGenError(f"generated dispatcher name '{disp}' collides with an existing/generated name")
            generated_names.add(disp)
            for op in iface.ops:
                opn = sanitize(op.name)
                for gname in (f"{ipfx}-{opn}", f"{ipfx}-{opn}-server"):
                    if gname in self.checked.functions or gname in self.checked.externs or gname in generated_names:
                        raise IPCGenError(f"generated function name '{gname}' collides with an existing/generated name")
                    generated_names.add(gname)
                for pname, pty in op.params:
                    if pty == VOID or pty == NEVER:
                        raise IPCGenError(f"interface op '{iface.name}.{op.name}' has invalid parameter type {pty}")
                    wire_size(pty, self.checked)
                if op.ret != VOID:
                    wire_size(op.ret, self.checked)
        types = self.collect_types()
        self.emit_prelude()
        for ty in types:
            self.emit_type_codec(ty)
        for iface in self.ifaces:
            self.emit_interface_stubs(iface)
        return "\n".join(self.lines) + "\n"

    # ------------------------------------------------------------------
    # Prelude
    # ------------------------------------------------------------------

    def emit_prelude(self) -> None:
        self.emit("; generated by tools/cardinal_lisp/ipcgen.py - do not edit")
        if "ipc-call" not in self.checked.externs:
            self.emit('(extern "cardinal" ipc-call [endpoint cap op u32 req bytes] -> bytes)')
        if "ipc-call-oneway" not in self.checked.externs:
            self.emit('(extern "cardinal" ipc-call-oneway [endpoint cap op u32 req bytes] -> void)')
        if "ipc-cap-valid" not in self.checked.externs:
            self.emit('(extern "cardinal" ipc-cap-valid [c cap] -> bool)')
        self.emit("")
        self.emit("(type CardinalWireCursor (struct [b bytes] [off u64]))")
        self.emit("")
        self.emit("(fn cardinal-wire-need [c CardinalWireCursor n u64] -> void")
        self.emit("  (let [b (field c b) off (field c off)]")
        self.emit('    (if (> (+ off n) (bytes-len b)) (panic "wire read out of bounds") (do))))')
        self.emit("")
        self.emit("(fn cardinal-wire-cursor-end [c CardinalWireCursor] -> void")
        self.emit("  (let [b (field c b) off (field c off)]")
        self.emit('    (if (!= off (bytes-len b)) (panic "wire size mismatch") (do))))')
        self.emit("")
        self.emit("(fn cardinal-wire-require-len [b bytes expected u64] -> void")
        self.emit('  (if (!= (bytes-len b) expected) (panic "wire size mismatch") (do)))')
        self.emit("")
        self.emit("(fn cardinal-wire-require-max [b bytes max u64] -> void")
        self.emit('  (if (> (bytes-len b) max) (panic "wire size exceeds limit") (do)))')
        self.emit("")
        self.emit("(fn cardinal-wire-precheck [n u64 max u64] -> void")
        self.emit('  (if (> n max) (panic "wire size exceeds limit") (do)))')
        self.emit("")
        self.emit("(fn cardinal-wire-size-add [a u64 b u64 max u64] -> u64")
        self.emit("  (do")
        self.emit('    (if (> a max) (panic "wire size exceeds limit") (do))')
        self.emit('    (if (> b (- max a)) (panic "wire size exceeds limit") (do))')
        self.emit("    (+ a b)))")
        self.emit("")
        self.emit("(fn cardinal-wire-size-mul [n u64 size u64 max u64] -> u64")
        self.emit("  (if (== size 0)")
        self.emit("      0")
        self.emit("      (if (> n (/ max size))")
        self.emit('          (panic "wire size exceeds limit")')
        self.emit("          (* n size))))")
        self.emit("")
        self.emit("(fn cardinal-wire-size-bytes [v bytes max u64] -> u64")
        self.emit("  (cardinal-wire-size-add 4 (bytes-len v) max))")
        self.emit("")
        self.emit("(fn cardinal-wire-size-str [v str max u64] -> u64")
        self.emit("  (cardinal-wire-size-add 4 (str-byte-len v) max))")
        self.emit("")
        self.emit("(fn cardinal-wire-skip [(mut c CardinalWireCursor) n u64] -> void")
        self.emit("  (let [off (field c off)]")
        self.emit("    (do")
        self.emit("      (cardinal-wire-need c n)")
        self.emit("      (set-field! c off (+ off n)))))")
        self.emit("")
        self.emit("(fn cardinal-wire-skip-zero [(mut c CardinalWireCursor) n u64] -> void")
        self.emit("  (let [b (field c b) off (field c off)]")
        self.emit("    (do")
        self.emit("      (cardinal-wire-need c n)")
        self.emit("      (var i u64 0)")
        self.emit("      (while (< i n)")
        self.emit("        (if (!= (bytes-get b (+ off i)) 0)")
        self.emit('            (panic "wire nonzero padding")')
        self.emit("            (do))")
        self.emit("        (set! i (+ i 1)))")
        self.emit("      (set-field! c off (+ off n)))))")
        self.emit("")
        self.emit("(fn cardinal-wire-check-u32 [n u64] -> u32")
        self.emit("  (if (> n 4294967295)")
        self.emit('      (panic "wire length overflow")')
        self.emit("      (as n u32)))")
        self.emit("")
        self.emit("(fn cardinal-wire-pad [b bytes n u64] -> void")
        self.emit("  (do")
        self.emit("    (var i u64 0)")
        self.emit("    (while (< i n)")
        self.emit("      (bytes-push! b 0)")
        self.emit("      (set! i (+ i 1)))")
        self.emit("    (do)))")
        self.emit("")
        self.emit("(fn cardinal-wire-validate-cap [c cap] -> void")
        self.emit("  (if (ipc-cap-valid c)")
        self.emit("      (do)")
        self.emit('      (panic "invalid capability")))')
        self.emit("")
        # Encode helpers
        self.emit("(fn cardinal-wire-put-u8 [b bytes v u8] -> void (bytes-push! b v))")
        self.emit("(fn cardinal-wire-put-i8 [b bytes v i8] -> void (cardinal-wire-put-u8 b (as v u8)))")
        self.emit("""(fn cardinal-wire-put-u16 [b bytes v u16] -> void
  (do
    (bytes-push! b (as (& v 255) u8))
    (bytes-push! b (as (& (>> v 8) 255) u8))))""")
        self.emit("(fn cardinal-wire-put-i16 [b bytes v i16] -> void (cardinal-wire-put-u16 b (as v u16)))")
        self.emit("""(fn cardinal-wire-put-u32 [b bytes v u32] -> void
  (do
    (bytes-push! b (as (& v 255) u8))
    (bytes-push! b (as (& (>> v 8) 255) u8))
    (bytes-push! b (as (& (>> v 16) 255) u8))
    (bytes-push! b (as (& (>> v 24) 255) u8))))""")
        self.emit("(fn cardinal-wire-put-i32 [b bytes v i32] -> void (cardinal-wire-put-u32 b (as v u32)))")
        self.emit("""(fn cardinal-wire-put-u64 [b bytes v u64] -> void
  (do
    (bytes-push! b (as (& v 255) u8))
    (bytes-push! b (as (& (>> v 8) 255) u8))
    (bytes-push! b (as (& (>> v 16) 255) u8))
    (bytes-push! b (as (& (>> v 24) 255) u8))
    (bytes-push! b (as (& (>> v 32) 255) u8))
    (bytes-push! b (as (& (>> v 40) 255) u8))
    (bytes-push! b (as (& (>> v 48) 255) u8))
    (bytes-push! b (as (& (>> v 56) 255) u8))))""")
        self.emit("(fn cardinal-wire-put-i64 [b bytes v i64] -> void (cardinal-wire-put-u64 b (as v u64)))")
        self.emit("(fn cardinal-wire-put-usize [b bytes v usize] -> void (cardinal-wire-put-u64 b (as v u64)))")
        self.emit("(fn cardinal-wire-put-cap [b bytes v cap] -> void (cardinal-wire-put-u64 b (as v u64)))")
        self.emit("(fn cardinal-wire-put-bool [b bytes v bool] -> void (if v (bytes-push! b 1) (bytes-push! b 0)))")
        self.emit("(fn cardinal-wire-put-f32 [b bytes v f32] -> void (cardinal-wire-put-u32 b (f32-bits v)))")
        self.emit("(fn cardinal-wire-put-f64 [b bytes v f64] -> void (cardinal-wire-put-u64 b (f64-bits v)))")
        self.emit("""(fn cardinal-wire-encode-bytes [b bytes v bytes] -> void
  (do
    (cardinal-wire-put-u32 b (cardinal-wire-check-u32 (bytes-len v)))
    (var i u64 0)
    (while (< i (bytes-len v))
      (bytes-push! b (bytes-get v i))
      (set! i (+ i 1)))
    (do)))""")
        self.emit("(fn cardinal-wire-encode-str [b bytes v str] -> void (cardinal-wire-encode-bytes b (bytes-from-str v)))")
        self.emit("")
        # Byte-level get helpers used by cursor decoders.
        self.emit("""(fn cardinal-wire-get-u8 [b bytes off u64] -> u8
  (do
    (if (>= off (bytes-len b)) (panic "wire read out of bounds") (do))
    (bytes-get b off)))""")
        self.emit("(fn cardinal-wire-get-i8 [b bytes off u64] -> i8 (as (cardinal-wire-get-u8 b off) i8))")
        self.emit("""(fn cardinal-wire-get-u16 [b bytes off u64] -> u16
  (do
    (if (> (+ off 2) (bytes-len b)) (panic "wire read out of bounds") (do))
    (| (as (bytes-get b off) u16)
       (<< (as (bytes-get b (+ off 1)) u16) 8))))""")
        self.emit("(fn cardinal-wire-get-i16 [b bytes off u64] -> i16 (as (cardinal-wire-get-u16 b off) i16))")
        self.emit("""(fn cardinal-wire-get-u32 [b bytes off u64] -> u32
  (do
    (if (> (+ off 4) (bytes-len b)) (panic "wire read out of bounds") (do))
    (| (as (bytes-get b off) u32)
       (| (<< (as (bytes-get b (+ off 1)) u32) 8)
          (| (<< (as (bytes-get b (+ off 2)) u32) 16)
             (<< (as (bytes-get b (+ off 3)) u32) 24))))))""")
        self.emit("(fn cardinal-wire-get-i32 [b bytes off u64] -> i32 (as (cardinal-wire-get-u32 b off) i32))")
        self.emit("""(fn cardinal-wire-get-u64 [b bytes off u64] -> u64
  (do
    (if (> (+ off 8) (bytes-len b)) (panic "wire read out of bounds") (do))
    (| (as (bytes-get b off) u64)
       (| (<< (as (bytes-get b (+ off 1)) u64) 8)
          (| (<< (as (bytes-get b (+ off 2)) u64) 16)
             (| (<< (as (bytes-get b (+ off 3)) u64) 24)
                (| (<< (as (bytes-get b (+ off 4)) u64) 32)
                   (| (<< (as (bytes-get b (+ off 5)) u64) 40)
                      (| (<< (as (bytes-get b (+ off 6)) u64) 48)
                         (<< (as (bytes-get b (+ off 7)) u64) 56))))))))))""")
        self.emit("(fn cardinal-wire-get-i64 [b bytes off u64] -> i64 (as (cardinal-wire-get-u64 b off) i64))")
        self.emit("(fn cardinal-wire-get-usize [b bytes off u64] -> usize (as (cardinal-wire-get-u64 b off) usize))")
        self.emit("(fn cardinal-wire-get-cap [b bytes off u64] -> cap (as (cardinal-wire-get-u64 b off) cap))")
        self.emit("""(fn cardinal-wire-get-bool [b bytes off u64] -> bool
  (let [v (cardinal-wire-get-u8 b off)]
    (if (== v 0) false (if (== v 1) true (panic "wire bool out of range")))))""")
        self.emit("(fn cardinal-wire-get-f32 [b bytes off u64] -> f32 (bits-f32 (cardinal-wire-get-u32 b off)))")
        self.emit("(fn cardinal-wire-get-f64 [b bytes off u64] -> f64 (bits-f64 (cardinal-wire-get-u64 b off)))")
        self.emit("")
        # Cursor decoders
        self.emit("""(fn cardinal-wire-decode-u8 [(mut c CardinalWireCursor)] -> u8
  (let [b (field c b) off (field c off)]
    (do
      (cardinal-wire-need c 1)
      (let [v (bytes-get b off)]
        (do (set-field! c off (+ off 1)) v)))))""")
        for name, size, getter, typ in [
            ("u16", 2, "cardinal-wire-get-u16", "u16"),
            ("i16", 2, "cardinal-wire-get-i16", "i16"),
            ("u32", 4, "cardinal-wire-get-u32", "u32"),
            ("i32", 4, "cardinal-wire-get-i32", "i32"),
            ("u64", 8, "cardinal-wire-get-u64", "u64"),
            ("i64", 8, "cardinal-wire-get-i64", "i64"),
            ("usize", 8, "cardinal-wire-get-usize", "usize"),
            ("cap", 8, "cardinal-wire-get-cap", "cap"),
            ("f32", 4, "cardinal-wire-get-f32", "f32"),
            ("f64", 8, "cardinal-wire-get-f64", "f64"),
        ]:
            self.emit(f"""(fn cardinal-wire-decode-{name} [(mut c CardinalWireCursor)] -> {typ}
  (let [b (field c b) off (field c off)]
    (do
      (cardinal-wire-need c {size})
      (let [v ({getter} b off)]
        (do (set-field! c off (+ off {size})) v)))))""")
        self.emit("""(fn cardinal-wire-decode-i8 [(mut c CardinalWireCursor)] -> i8
  (let [b (field c b) off (field c off)]
    (do
      (cardinal-wire-need c 1)
      (let [v (cardinal-wire-get-i8 b off)]
        (do (set-field! c off (+ off 1)) v)))))""")
        self.emit("""(fn cardinal-wire-decode-bool [(mut c CardinalWireCursor)] -> bool
  (let [v (cardinal-wire-decode-u8 c)]
    (if (== v 0) false (if (== v 1) true (panic "wire bool out of range")))))""")
        self.emit("""(fn cardinal-wire-decode-bytes [(mut c CardinalWireCursor)] -> bytes
  (let [n (as (cardinal-wire-decode-u32 c) u64)]
    (do
      (cardinal-wire-need c n)
      (let [b (field c b) off (field c off)]
        (let [out (bytes-new n)]
          (do
            (var i u64 0)
            (while (< i n)
              (bytes-push! out (bytes-get b (+ off i)))
              (set! i (+ i 1)))
            (set-field! c off (+ off n))
            out))))))""")
        self.emit("(fn cardinal-wire-decode-str [(mut c CardinalWireCursor)] -> str (bytes-to-str (cardinal-wire-decode-bytes c)))")
        self.emit("")

    # ------------------------------------------------------------------
    # Type codecs
    # ------------------------------------------------------------------

    def emit_type_codec(self, ty: Type) -> None:
        if isinstance(ty, StructType):
            tn = type_key(ty)
            sdef = self.checked.structs[ty.name]
            self.emit(f"(fn cardinal-wire-encode-{tn} [b bytes v {ty.name}] -> void")
            if not sdef.fields:
                self.emit("  (do))")
            else:
                self.emit("  (do")
                for f in sdef.fields:
                    self.emit(f"    {self.encode_expr(f.ty, 'b', f'(field v {f.name})')}")
                self.emit("    (do)))")
            self.emit("")
            self.emit(f"(fn cardinal-wire-decode-{tn} [(mut c CardinalWireCursor)] -> {ty.name}")
            if not sdef.fields:
                self.emit(f"  ({ty.name}))")
            else:
                bindings = []
                for idx, f in enumerate(sdef.fields):
                    bindings.append(f"f{idx} {self.decode_expr(f.ty, 'c')}")
                self.emit("  (let [" + " ".join(bindings) + "]")
                args = " ".join(f"f{i}" for i in range(len(sdef.fields)))
                self.emit(f"    ({ty.name} {args})))")
            self.emit("")
            self.emit(f"(fn cardinal-wire-validate-{tn} [v {ty.name}] -> void")
            if not sdef.fields:
                self.emit("  (do))")
            else:
                self.emit("  (do")
                for f in sdef.fields:
                    self.emit(f"    {self.validate_expr(f.ty, f'(field v {f.name})')}")
                self.emit("    (do)))")
            self.emit("")
            if wire_size(ty, self.checked) is None:
                self.emit(f"(fn cardinal-wire-size-{tn} [v {ty.name} max u64] -> u64")
                self.emit("  (do")
                self.emit("    (var total u64 0)")
                for f in sdef.fields:
                    sexpr = self.size_expr(f.ty, f"(field v {f.name})", "max")
                    self.emit(f"    (set! total (cardinal-wire-size-add total {sexpr} max))")
                self.emit("    total))")
                self.emit("")
        elif isinstance(ty, EnumType):
            tn = type_key(ty)
            edef = self.checked.enums[ty.name]
            if not edef.variants:
                raise IPCGenError(f"enum '{ty.name}' has no variants")
            dynamic = wire_size(ty, self.checked) is None
            payload_sizes: List[Optional[int]] = []
            for v in edef.variants:
                if v.payload is None:
                    payload_sizes.append(0)
                else:
                    payload_sizes.append(wire_size(v.payload, self.checked))
            max_payload = 0 if dynamic else max(sz or 0 for sz in payload_sizes)
            self.emit(f"(fn cardinal-wire-encode-{tn} [b bytes v {ty.name}] -> void")
            self.emit("  (match v")
            for idx, v in enumerate(edef.variants):
                if dynamic:
                    if v.payload is None:
                        self.emit(f"    (({v.name})")
                        self.emit(f"      (cardinal-wire-put-u32 b {idx}))")
                    else:
                        self.emit(f"    (({v.name} x)")
                        self.emit(f"      (do (cardinal-wire-put-u32 b {idx})")
                        self.emit(f"          {self.encode_expr(v.payload, 'b', 'x')}))")
                else:
                    pad = max_payload - (payload_sizes[idx] or 0)
                    if v.payload is None:
                        self.emit(f"    (({v.name})")
                        self.emit(f"      (do (cardinal-wire-put-u32 b {idx}) (cardinal-wire-pad b {pad})))")
                    else:
                        self.emit(f"    (({v.name} x)")
                        self.emit(f"      (do (cardinal-wire-put-u32 b {idx})")
                        self.emit(f"          {self.encode_expr(v.payload, 'b', 'x')}")
                        self.emit(f"          (cardinal-wire-pad b {pad})))")
            self.emit("    ))")
            self.emit("")
            self.emit(f"(fn cardinal-wire-decode-{tn} [(mut c CardinalWireCursor)] -> {ty.name}")
            self.emit("  (match (cardinal-wire-decode-u32 c)")
            for idx, v in enumerate(edef.variants):
                if dynamic:
                    if v.payload is None:
                        self.emit(f"    ({idx} ({ty.name}.{v.name}))")
                    else:
                        payload = self.decode_expr(v.payload, "c")
                        self.emit(f"    ({idx} ({ty.name}.{v.name} {payload}))")
                else:
                    pad = max_payload - (payload_sizes[idx] or 0)
                    if v.payload is None:
                        if pad == 0:
                            self.emit(f"    ({idx} ({ty.name}.{v.name}))")
                        else:
                            self.emit(f"    ({idx} (do (cardinal-wire-skip-zero c {pad}) ({ty.name}.{v.name})))")
                    else:
                        payload = self.decode_expr(v.payload, "c")
                        if pad == 0:
                            self.emit(f"    ({idx} ({ty.name}.{v.name} {payload}))")
                        else:
                            self.emit(f"    ({idx} (let [x {payload}] (do (cardinal-wire-skip-zero c {pad}) ({ty.name}.{v.name} x))))")
            self.emit('    (_ (panic "invalid enum tag"))))')
            self.emit("")
            self.emit(f"(fn cardinal-wire-validate-{tn} [v {ty.name}] -> void")
            self.emit("  (match v")
            for v in edef.variants:
                if v.payload is None:
                    self.emit(f"    (({v.name}) (do))")
                else:
                    self.emit(f"    (({v.name} x) {self.validate_expr(v.payload, 'x')})")
            self.emit("  ))")
            self.emit("")
            if dynamic:
                self.emit(f"(fn cardinal-wire-size-{tn} [v {ty.name} max u64] -> u64")
                self.emit("  (match v")
                for v in edef.variants:
                    if v.payload is None:
                        self.emit(f"    (({v.name}) 4)")
                    else:
                        sexpr = self.size_expr(v.payload, "x", "max")
                        self.emit(f"    (({v.name} x) (cardinal-wire-size-add 4 {sexpr} max))")
                self.emit("  ))")
                self.emit("")
        elif isinstance(ty, VecType):
            tn = type_key(ty)
            tname = type_lisp_name(ty)
            elem = ty.elem
            elem_type = type_lisp_name(elem)
            self.emit(f"(fn cardinal-wire-encode-{tn} [b bytes v {tname}] -> void")
            self.emit("  (do")
            self.emit("    (cardinal-wire-put-u32 b (cardinal-wire-check-u32 (vec-len v)))")
            self.emit("    (var i u64 0)")
            self.emit("    (while (< i (vec-len v))")
            self.emit(f"      {self.encode_expr(elem, 'b', '(vec-get v i)')}")
            self.emit("      (set! i (+ i 1)))")
            self.emit("    (do)))")
            self.emit("")
            self.emit(f"(fn cardinal-wire-decode-{tn} [(mut c CardinalWireCursor)] -> {tname}")
            self.emit("  (let [n (as (cardinal-wire-decode-u32 c) u64)]")
            self.emit(f"    (let [out (vec-new {elem_type})]")
            self.emit("      (do")
            self.emit("        (var i u64 0)")
            self.emit("        (while (< i n)")
            self.emit(f"          (vec-push! out {self.decode_expr(elem, 'c')})")
            self.emit("          (set! i (+ i 1)))")
            self.emit("        out))))")
            self.emit("")
            self.emit(f"(fn cardinal-wire-validate-{tn} [v {tname}] -> void")
            self.emit("  (do")
            self.emit("    (var i u64 0)")
            self.emit("    (while (< i (vec-len v))")
            self.emit(f"      {self.validate_expr(elem, '(vec-get v i)')}")
            self.emit("      (set! i (+ i 1)))")
            self.emit("    (do)))")
            self.emit("")
            elem_sz = wire_size(elem, self.checked)
            self.emit(f"(fn cardinal-wire-size-{tn} [v {tname} max u64] -> u64")
            if elem_sz is not None:
                self.emit(f"  (cardinal-wire-size-add 4 (cardinal-wire-size-mul (vec-len v) {elem_sz} max) max))")
            else:
                self.emit("  (do")
                self.emit("    (var total u64 0)")
                self.emit("    (set! total (cardinal-wire-size-add total 4 max))")
                self.emit("    (var i u64 0)")
                self.emit("    (while (< i (vec-len v))")
                sexpr = self.size_expr(elem, "(vec-get v i)", "max")
                self.emit(f"      (set! total (cardinal-wire-size-add total {sexpr} max))")
                self.emit("      (set! i (+ i 1)))")
                self.emit("    total))")
            self.emit("")

    # ------------------------------------------------------------------
    # Interface stubs
    # ------------------------------------------------------------------

    def emit_interface_stubs(self, iface: InterfaceDef) -> None:
        ipfx = sanitize(iface.name)
        for op_idx, op in enumerate(iface.ops):
            opn = sanitize(op.name)
            client_name = f"{ipfx}-{opn}"
            impl_name = f"{ipfx}-{opn}-impl"
            server_name = f"{ipfx}-{opn}-server"
            param_sizes = [wire_size(pty, self.checked) for _, pty in op.params]
            req_fixed = None if any(s is None for s in param_sizes) else sum(s for s in param_sizes if s is not None)
            rep_fixed = 0 if op.ret == VOID else wire_size(op.ret, self.checked)

            param_names = {pname for pname, _ in op.params}
            # --- client stub ---
            endpoint_var = fresh_name("endpoint", param_names)
            req_var = fresh_name("req", param_names | {endpoint_var})
            rep_var = fresh_name("rep", param_names | {endpoint_var, req_var})
            cur_var = fresh_name("cur", param_names | {endpoint_var, req_var, rep_var})
            res_var = fresh_name("res", param_names | {endpoint_var, req_var, rep_var, cur_var})
            param_parts = [f"{endpoint_var} cap"]
            for pname, pty in op.params:
                param_parts.append(f"{pname} {type_lisp_name(pty)}")
            params_sig = " ".join(param_parts)
            ret_name = "void" if op.ret == VOID else type_lisp_name(op.ret)
            self.emit(f"(fn {client_name} [{params_sig}] -> {ret_name}")
            self.emit("  (do")
            self.emit(f"    (cardinal-wire-validate-cap {endpoint_var})")
            for pname, pty in op.params:
                self.emit(f"    {self.validate_expr(pty, pname)}")
            if req_fixed is None:
                size_var = fresh_name("size", param_names | {endpoint_var, req_var, rep_var, cur_var, res_var})
                self.emit(f"    (var {size_var} u64 0)")
                for pname, pty in op.params:
                    sexpr = self.size_expr(pty, pname, str(self.max_wire))
                    self.emit(f"    (set! {size_var} (cardinal-wire-size-add {size_var} {sexpr} {self.max_wire}))")
            self.emit(f"    (let [{req_var} (bytes-new {req_fixed if req_fixed is not None else 0})]")
            self.emit("      (do")
            for pname, pty in op.params:
                self.emit(f"        {self.encode_expr(pty, req_var, pname)}")
            self.emit(f"        (cardinal-wire-require-max {req_var} {self.max_wire})")
            if op.oneway:
                self.emit(f"        (ipc-call-oneway {endpoint_var} {op_idx} {req_var})")
            else:
                self.emit(f"        (let [{rep_var} (ipc-call {endpoint_var} {op_idx} {req_var})]")
                self.emit("          (do")
                self.emit(f"            (cardinal-wire-require-max {rep_var} {self.max_wire})")
                if rep_fixed is not None:
                    self.emit(f"            (cardinal-wire-require-len {rep_var} {rep_fixed})")
                if op.ret != VOID:
                    dec = self.decode_expr(op.ret, cur_var)
                    self.emit("            (do")
                    self.emit(f"              (var {cur_var} CardinalWireCursor (CardinalWireCursor {rep_var} 0))")
                    self.emit(f"              (let [{res_var} {dec}]")
                    self.emit("                (do")
                    self.emit(f"                  (cardinal-wire-cursor-end {cur_var})")
                    self.emit(f"                  {self.validate_expr(op.ret, res_var)}")
                    self.emit(f"                  {res_var}")
                    self.emit("                )")
                    self.emit("              )")
                    self.emit("            )")
                self.emit("          )")
                self.emit("        )")
            self.emit("      )")
            self.emit("    )")
            self.emit("  )")
            self.emit(")")
            self.emit("")

            # --- server handler stub ---
            srv_req = fresh_name("req", param_names)
            srv_cur = fresh_name("cur", param_names | {srv_req})
            srv_res = fresh_name("res", param_names | {srv_req, srv_cur})
            srv_out = fresh_name("out", param_names | {srv_req, srv_cur, srv_res})
            self.emit(f"(fn {server_name} [{srv_req} bytes] -> bytes")
            self.emit("  (do")
            self.emit(f"    (cardinal-wire-require-max {srv_req} {self.max_wire})")
            if req_fixed is not None:
                self.emit(f"    (cardinal-wire-require-len {srv_req} {req_fixed})")
            if op.params:
                self.emit("    (do")
                self.emit(f"      (var {srv_cur} CardinalWireCursor (CardinalWireCursor {srv_req} 0))")
                bindings = []
                for pname, pty in op.params:
                    bindings.append(f"{pname} {self.decode_expr(pty, srv_cur)}")
                self.emit("      (let [" + " ".join(bindings) + "]")
                self.emit("        (do")
                self.emit(f"          (cardinal-wire-cursor-end {srv_cur})")
                indent = "          "
            else:
                indent = "    "
            for pname, pty in op.params:
                self.emit(f"{indent}{self.validate_expr(pty, pname)}")
            arg_str = " ".join(pname for pname, _ in op.params)
            call_expr = f"({impl_name} {arg_str})" if arg_str else f"({impl_name})"
            if op.ret == VOID:
                self.emit(f"{indent}{call_expr}")
                self.emit(f"{indent}(bytes-new 0)")
            else:
                self.emit(f"{indent}(let [{srv_res} {call_expr}]")
                self.emit(f"{indent}  (do")
                self.emit(f"{indent}    {self.validate_expr(op.ret, srv_res)}")
                if rep_fixed is None:
                    sexpr = self.size_expr(op.ret, srv_res, str(self.max_wire))
                    self.emit(f"{indent}    (cardinal-wire-precheck {sexpr} {self.max_wire})")
                self.emit(f"{indent}    (let [{srv_out} (bytes-new {rep_fixed if rep_fixed is not None else 0})]")
                self.emit(f"{indent}      (do")
                self.emit(f"{indent}        {self.encode_expr(op.ret, srv_out, srv_res)}")
                self.emit(f"{indent}        (cardinal-wire-require-max {srv_out} {self.max_wire})")
                self.emit(f"{indent}        {srv_out}))))")
            if op.params:
                self.emit("        )")
                self.emit("      )")
                self.emit("    )")
            self.emit("  )")
            self.emit(")")
            self.emit("")

        # --- dispatcher ---
        self.emit(f"(fn {ipfx}-dispatch [op u32 req bytes] -> bytes")
        self.emit("  (match op")
        for op_idx, op in enumerate(iface.ops):
            opn = sanitize(op.name)
            self.emit(f"    ({op_idx} ({ipfx}-{opn}-server req))")
        self.emit('    (_ (panic "unknown interface op"))))')
        self.emit("")


def generate_stubs(checked: CheckedProgram, interface_names: Optional[Sequence[str]] = None,
                   max_wire: int = DEFAULT_MAX_WIRE) -> str:
    return StubGenerator(checked, interface_names, max_wire).generate()


def generate_stubs_from_source(source: str, filename: str = "<input>",
                               interface_names: Optional[Sequence[str]] = None,
                               max_wire: int = DEFAULT_MAX_WIRE) -> str:
    prog = Program(source, filename)
    return generate_stubs(prog.checked, interface_names, max_wire)


def main(argv: List[str]) -> int:
    if len(argv) < 2:
        print("usage: ipcgen.py <file.cardl> [-o out.cardl] [--interface Name ...] [--max-wire N]", file=sys.stderr)
        return 2
    in_path = argv[1]
    args = argv[2:]
    out_path = None
    max_wire = DEFAULT_MAX_WIRE
    if "-o" in args:
        i = args.index("-o") + 1
        if i >= len(args):
            print("missing path after -o", file=sys.stderr)
            return 2
        out_path = args[i]
    if "--max-wire" in args:
        i = args.index("--max-wire") + 1
        if i >= len(args):
            print("missing value after --max-wire", file=sys.stderr)
            return 2
        max_wire = int(args[i], 0)
    names = None
    if "--interface" in args:
        names = []
        i = args.index("--interface") + 1
        while i < len(args) and not args[i].startswith("-"):
            names.append(args[i])
            i += 1
    try:
        src = Path(in_path).read_text(encoding="utf-8")
        out = generate_stubs_from_source(src, in_path, names, max_wire)
        if out_path is not None:
            Path(out_path).write_text(out, encoding="utf-8")
        else:
            sys.stdout.write(out)
        return 0
    except Exception as e:
        print(f"error: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
