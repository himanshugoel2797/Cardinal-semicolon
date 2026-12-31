#!/usr/bin/env python3
"""Generate typed Cardinal Lisp IPC client/server stubs from interfaces.

Input: a type-checked Cardinal Lisp program containing one or more `interface`
declarations (and the types they reference). Output: Cardinal Lisp source that
can be appended to the module:

  * typed client stubs: `(Interface-op endpoint-cap args...) -> ret`
  * typed server handlers: `(Interface-op-server req-bytes) -> reply-bytes`
  * a dispatcher: `(Interface-dispatch op req-bytes) -> reply-bytes`
  * generated request/reply wire codecs for fixed-size types
  * wire-size validation (`wire-require-len`) and recursive capability
    validation (`ipc-cap-valid`) before/after transport calls

Wire format (CRDT-style fixed wire layout; distinct from native memory layout):
  * little-endian integers, f32/f64 IEEE bits, bool = 0/1 byte, cap = u64
  * struct: fields in declaration order, no padding
  * enum: u32 variant tag + fixed payload area (max payload size, zero padded)
  * dynamic types (str/bytes/vec) are not yet supported by fixed-size stubs

Transport imports expected from the host:
  (extern "cardinal" ipc-call [endpoint cap op u32 req bytes] -> bytes)
  (extern "cardinal" ipc-call-oneway [endpoint cap op u32 req bytes] -> void)
  (extern "cardinal" ipc-cap-valid [c cap] -> bool)

Usage:
  python3 tools/cardinal_lisp/ipcgen.py file.cardl [-o out.cardl]
      [--interface Name ...]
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


class IPCGenError(Exception):
    pass


def sanitize(name: str) -> str:
    out = re.sub(r"[^A-Za-z0-9_-]", "_", name)
    if not out or out[0].isdigit():
        out = "_" + out
    return out


def align_up(v: int, a: int) -> int:
    if a <= 1:
        return v
    return (v + a - 1) & ~(a - 1)


# ---------------------------------------------------------------------------
# Wire layout / supported types
# ---------------------------------------------------------------------------

PRIM_SUFFIX = {
    "void": "void",
    "bool": "bool",
    "i8": "i8", "u8": "u8",
    "i16": "i16", "u16": "u16",
    "i32": "i32", "u32": "u32",
    "i64": "i64", "u64": "u64",
    "usize": "u64",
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


def wire_size(ty: Type, checked: CheckedProgram, visiting: Optional[Set[str]] = None) -> int:
    if isinstance(ty, PrimType):
        if ty.name not in PRIM_WIRE_SIZE:
            raise IPCGenError(f"type '{ty.name}' is not supported in fixed-size IPC stubs")
        return PRIM_WIRE_SIZE[ty.name]
    if isinstance(ty, StructType):
        visiting = visiting or set()
        if ty.name in visiting:
            raise IPCGenError(f"recursive by-value struct '{ty.name}' not supported in IPC stubs")
        visiting.add(ty.name)
        try:
            sdef = checked.structs[ty.name]
            return sum(wire_size(f.ty, checked, visiting) for f in sdef.fields)
        finally:
            visiting.remove(ty.name)
    if isinstance(ty, EnumType):
        visiting = visiting or set()
        if ty.name in visiting:
            raise IPCGenError(f"recursive by-value enum '{ty.name}' not supported in IPC stubs")
        visiting.add(ty.name)
        try:
            edef = checked.enums[ty.name]
            max_payload = 0
            for v in edef.variants:
                if v.payload is not None:
                    sz = wire_size(v.payload, checked, visiting)
                    if sz > max_payload:
                        max_payload = sz
            return 4 + max_payload
        finally:
            visiting.remove(ty.name)
    if isinstance(ty, VecType):
        raise IPCGenError("(vec T) is not supported in fixed-size IPC stubs")
    raise IPCGenError(f"unsupported type in IPC stub: {ty!r}")


# ---------------------------------------------------------------------------
# Generated source helpers
# ---------------------------------------------------------------------------


def off_expr(base: str, off: int) -> str:
    if off == 0:
        return base
    return f"(+ {base} {off})"


class StubGenerator:
    def __init__(self, checked: CheckedProgram, interface_names: Optional[Sequence[str]] = None):
        self.checked = checked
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
        self.generated_types: Set[str] = set()

    def emit(self, line: str = "") -> None:
        self.lines.append(line)

    def type_helpers(self, ty: Type) -> Tuple[str, str, str]:
        """Return (put/encode helper, get/decode helper, validate helper)."""
        if isinstance(ty, PrimType):
            if ty.name == "void":
                return ("", "", "")
            suffix = PRIM_SUFFIX.get(ty.name)
            if suffix is None:
                raise IPCGenError(f"type '{ty.name}' not supported in IPC stubs")
            return (f"wire-put-{suffix}", f"wire-get-{suffix}", "validate-cap" if ty == CAP else "")
        if isinstance(ty, StructType):
            tn = sanitize(ty.name)
            return (f"wire-encode-{tn}", f"wire-decode-{tn}", f"validate-{tn}")
        if isinstance(ty, EnumType):
            tn = sanitize(ty.name)
            return (f"wire-encode-{tn}", f"wire-decode-{tn}", f"validate-{tn}")
        raise IPCGenError(f"unsupported type in IPC stub: {ty!r}")

    def validate_expr(self, ty: Type, expr: str) -> str:
        if isinstance(ty, PrimType):
            if ty == CAP:
                return f"(validate-cap {expr})"
            return "(do)"
        if isinstance(ty, (StructType, EnumType)):
            return f"(validate-{sanitize(ty.name)} {expr})"
        raise IPCGenError(f"unsupported type in IPC stub: {ty!r}")

    def encode_expr(self, ty: Type, buf: str, expr: str) -> str:
        if isinstance(ty, PrimType):
            if ty == VOID:
                return "(do)"
            helper, _, _ = self.type_helpers(ty)
            return f"({helper} {buf} {expr})"
        if isinstance(ty, (StructType, EnumType)):
            helper, _, _ = self.type_helpers(ty)
            return f"({helper} {buf} {expr})"
        raise IPCGenError(f"unsupported type in IPC stub: {ty!r}")

    def decode_expr(self, ty: Type, buf: str, off: int) -> str:
        if isinstance(ty, PrimType):
            if ty == VOID:
                return "(do)"
            _, helper, _ = self.type_helpers(ty)
            return f"({helper} {buf} {off_expr('off' if buf == '__base__' else '0', off)})"
        raise IPCGenError("internal decode_expr misuse")

    def decode_at(self, ty: Type, buf: str, base: str, off: int) -> str:
        if isinstance(ty, PrimType):
            if ty == VOID:
                return "(do)"
            _, helper, _ = self.type_helpers(ty)
            return f"({helper} {buf} {off_expr(base, off)})"
        if isinstance(ty, (StructType, EnumType)):
            _, helper, _ = self.type_helpers(ty)
            return f"({helper} {buf} {off_expr(base, off)})"
        raise IPCGenError(f"unsupported type in IPC stub: {ty!r}")

    def collect_types(self) -> List[Type]:
        seen: Dict[str, Type] = {}

        def add(ty: Type) -> None:
            if isinstance(ty, PrimType):
                return
            if isinstance(ty, (StructType, EnumType)):
                key = ("s:" if isinstance(ty, StructType) else "e:") + ty.name
                if key in seen:
                    return
                seen[key] = ty
                if isinstance(ty, StructType):
                    for f in self.checked.structs[ty.name].fields:
                        add(f.ty)
                else:
                    for v in self.checked.enums[ty.name].variants:
                        if v.payload is not None:
                            add(v.payload)
            elif isinstance(ty, VecType):
                raise IPCGenError("(vec T) is not supported in fixed-size IPC stubs")

        for iface in self.ifaces:
            for op in iface.ops:
                for _, pty in op.params:
                    add(pty)
                add(op.ret)
        return sorted(seen.values(), key=lambda t: (type(t).__name__, getattr(t, "name", "")))

    def generate(self) -> str:
        # Validate all interface ops before emitting anything.
        for iface in self.ifaces:
            if not iface.ops:
                raise IPCGenError(f"interface '{iface.name}' has no operations")
            for op in iface.ops:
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

    def emit_prelude(self) -> None:
        self.emit("; generated by tools/cardinal_lisp/ipcgen.py - do not edit")
        self.emit('(extern "cardinal" ipc-call [endpoint cap op u32 req bytes] -> bytes)')
        self.emit('(extern "cardinal" ipc-call-oneway [endpoint cap op u32 req bytes] -> void)')
        self.emit('(extern "cardinal" ipc-cap-valid [c cap] -> bool)')
        self.emit("")
        # Generate byte/word helpers explicitly for clarity.
        self.emit("(fn wire-put-u8 [b bytes v u8] -> void (bytes-push! b v))")
        self.emit("(fn wire-put-i8 [b bytes v i8] -> void (wire-put-u8 b (as v u8)))")
        self.emit("""(fn wire-put-u16 [b bytes v u16] -> void
  (do
    (bytes-push! b (as (& v 255) u8))
    (bytes-push! b (as (& (>> v 8) 255) u8))))""")
        self.emit("(fn wire-put-i16 [b bytes v i16] -> void (wire-put-u16 b (as v u16)))")
        self.emit("""(fn wire-put-u32 [b bytes v u32] -> void
  (do
    (bytes-push! b (as (& v 255) u8))
    (bytes-push! b (as (& (>> v 8) 255) u8))
    (bytes-push! b (as (& (>> v 16) 255) u8))
    (bytes-push! b (as (& (>> v 24) 255) u8))))""")
        self.emit("(fn wire-put-i32 [b bytes v i32] -> void (wire-put-u32 b (as v u32)))")
        self.emit("""(fn wire-put-u64 [b bytes v u64] -> void
  (do
    (bytes-push! b (as (& v 255) u8))
    (bytes-push! b (as (& (>> v 8) 255) u8))
    (bytes-push! b (as (& (>> v 16) 255) u8))
    (bytes-push! b (as (& (>> v 24) 255) u8))
    (bytes-push! b (as (& (>> v 32) 255) u8))
    (bytes-push! b (as (& (>> v 40) 255) u8))
    (bytes-push! b (as (& (>> v 48) 255) u8))
    (bytes-push! b (as (& (>> v 56) 255) u8))))""")
        self.emit("(fn wire-put-i64 [b bytes v i64] -> void (wire-put-u64 b (as v u64)))")
        self.emit("(fn wire-put-usize [b bytes v usize] -> void (wire-put-u64 b (as v u64)))")
        self.emit("(fn wire-put-cap [b bytes v cap] -> void (wire-put-u64 b (as v u64)))")
        self.emit("(fn wire-put-bool [b bytes v bool] -> void (if v (bytes-push! b 1) (bytes-push! b 0)))")
        self.emit("(fn wire-put-f32 [b bytes v f32] -> void (wire-put-u32 b (f32-bits v)))")
        self.emit("(fn wire-put-f64 [b bytes v f64] -> void (wire-put-u64 b (f64-bits v)))")
        self.emit("")
        # primitive get helpers
        self.emit("""(fn wire-get-u8 [b bytes off u64] -> u8
  (do
    (if (>= off (bytes-len b)) (panic "wire read out of bounds") (do))
    (bytes-get b off)))""")
        self.emit("(fn wire-get-i8 [b bytes off u64] -> i8 (as (wire-get-u8 b off) i8))")
        self.emit("""(fn wire-get-u16 [b bytes off u64] -> u16
  (do
    (if (> (+ off 2) (bytes-len b)) (panic "wire read out of bounds") (do))
    (| (as (bytes-get b off) u16)
       (<< (as (bytes-get b (+ off 1)) u16) 8))))""")
        self.emit("(fn wire-get-i16 [b bytes off u64] -> i16 (as (wire-get-u16 b off) i16))")
        self.emit("""(fn wire-get-u32 [b bytes off u64] -> u32
  (do
    (if (> (+ off 4) (bytes-len b)) (panic "wire read out of bounds") (do))
    (| (as (bytes-get b off) u32)
       (| (<< (as (bytes-get b (+ off 1)) u32) 8)
          (| (<< (as (bytes-get b (+ off 2)) u32) 16)
             (<< (as (bytes-get b (+ off 3)) u32) 24))))))""")
        self.emit("(fn wire-get-i32 [b bytes off u64] -> i32 (as (wire-get-u32 b off) i32))")
        self.emit("""(fn wire-get-u64 [b bytes off u64] -> u64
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
        self.emit("(fn wire-get-i64 [b bytes off u64] -> i64 (as (wire-get-u64 b off) i64))")
        self.emit("(fn wire-get-usize [b bytes off u64] -> usize (as (wire-get-u64 b off) usize))")
        self.emit("(fn wire-get-cap [b bytes off u64] -> cap (as (wire-get-u64 b off) cap))")
        self.emit("""(fn wire-get-bool [b bytes off u64] -> bool
  (let [v (wire-get-u8 b off)]
    (if (== v 0) false (if (== v 1) true (panic "wire bool out of range")))))""")
        self.emit("(fn wire-get-f32 [b bytes off u64] -> f32 (bits-f32 (wire-get-u32 b off)))")
        self.emit("(fn wire-get-f64 [b bytes off u64] -> f64 (bits-f64 (wire-get-u64 b off)))")
        self.emit("")
        self.emit("""(fn wire-pad [b bytes n u64] -> void
  (do
    (var i u64 0)
    (while (< i n)
      (bytes-push! b 0)
      (set! i (+ i 1)))
    (do)))""")
        self.emit("""(fn wire-require-len [b bytes expected u64] -> void
  (if (!= (bytes-len b) expected)
      (panic "wire size mismatch")
      (do)))""")
        self.emit("""(fn validate-cap [c cap] -> void
  (if (ipc-cap-valid c)
      (do)
      (panic "invalid capability")))""")
        self.emit("")

    def emit_type_codec(self, ty: Type) -> None:
        if isinstance(ty, StructType):
            tn = sanitize(ty.name)
            sdef = self.checked.structs[ty.name]
            # wire offsets for fields (sequential, no padding)
            field_offsets = []
            off = 0
            for f in sdef.fields:
                field_offsets.append((f, off))
                off += wire_size(f.ty, self.checked)
            # encode
            self.emit(f"(fn wire-encode-{tn} [b bytes v {ty.name}] -> void")
            if not sdef.fields:
                self.emit("  (do))")
            else:
                self.emit("  (do")
                for f, _ in field_offsets:
                    self.emit(f"    {self.encode_expr(f.ty, 'b', f'(field v {f.name})')}")
                self.emit("    (do)))")
            self.emit("")
            # decode
            self.emit(f"(fn wire-decode-{tn} [b bytes off u64] -> {ty.name}")
            if not sdef.fields:
                self.emit(f"  ({ty.name}))")
            else:
                args = [self.decode_at(f.ty, "b", "off", o) for f, o in field_offsets]
                self.emit(f"  ({ty.name} " + " ".join(args) + "))")
            self.emit("")
            # validate
            self.emit(f"(fn validate-{tn} [v {ty.name}] -> void")
            if not sdef.fields:
                self.emit("  (do))")
            else:
                self.emit("  (do")
                for f, _ in field_offsets:
                    self.emit(f"    {self.validate_expr(f.ty, f'(field v {f.name})')}")
                self.emit("    (do)))")
            self.emit("")
        elif isinstance(ty, EnumType):
            tn = sanitize(ty.name)
            edef = self.checked.enums[ty.name]
            if not edef.variants:
                raise IPCGenError(f"enum '{ty.name}' has no variants")
            payload_sizes = [wire_size(v.payload, self.checked) if v.payload is not None else 0
                             for v in edef.variants]
            max_payload = max(payload_sizes)
            # encode
            self.emit(f"(fn wire-encode-{tn} [b bytes v {ty.name}] -> void")
            self.emit("  (match v")
            for idx, v in enumerate(edef.variants):
                pad = max_payload - payload_sizes[idx]
                if v.payload is None:
                    self.emit(f"    (({v.name})")
                    self.emit(f"      (do (wire-put-u32 b {idx}) (wire-pad b {pad})))")
                else:
                    self.emit(f"    (({v.name} x)")
                    self.emit(f"      (do (wire-put-u32 b {idx})")
                    self.emit(f"          {self.encode_expr(v.payload, 'b', 'x')}")
                    self.emit(f"          (wire-pad b {pad})))")
            self.emit("    ))")
            self.emit("")
            # decode
            self.emit(f"(fn wire-decode-{tn} [b bytes off u64] -> {ty.name}")
            self.emit("  (match (wire-get-u32 b off)")
            for idx, v in enumerate(edef.variants):
                if v.payload is None:
                    self.emit(f"    ({idx} ({ty.name}.{v.name}))")
                else:
                    payload = self.decode_at(v.payload, "b", "off", 4)
                    self.emit(f"    ({idx} ({ty.name}.{v.name} {payload}))")
            self.emit('    (_ (panic "invalid enum tag"))))')
            self.emit("")
            # validate
            self.emit(f"(fn validate-{tn} [v {ty.name}] -> void")
            self.emit("  (match v")
            for v in edef.variants:
                if v.payload is None:
                    self.emit(f"    (({v.name}) (do))")
                else:
                    self.emit(f"    (({v.name} x) {self.validate_expr(v.payload, 'x')})")
            self.emit("  ))")
            self.emit("")

    def emit_interface_stubs(self, iface: InterfaceDef) -> None:
        ipfx = sanitize(iface.name)
        for op_idx, op in enumerate(iface.ops):
            opn = sanitize(op.name)
            client_name = f"{ipfx}-{opn}"
            impl_name = f"{ipfx}-{opn}-impl"
            server_name = f"{ipfx}-{opn}-server"
            req_offsets = []
            off = 0
            for pname, pty in op.params:
                req_offsets.append((pname, pty, off))
                off += wire_size(pty, self.checked)
            req_size = off
            rep_size = wire_size(op.ret, self.checked) if op.ret != VOID else 0

            # --- client stub ---
            param_parts = ["endpoint cap"]
            for pname, pty in op.params:
                tname = pty.name if isinstance(pty, PrimType) else getattr(pty, "name", str(pty))
                param_parts.append(f"{pname} {tname}")
            params_sig = " ".join(param_parts)
            ret_name = "void" if op.ret == VOID else (op.ret.name if isinstance(op.ret, PrimType) else getattr(op.ret, "name", str(op.ret)))
            self.emit(f"(fn {client_name} [{params_sig}] -> {ret_name}")
            self.emit("  (do")
            self.emit("    (validate-cap endpoint)")
            for pname, pty in op.params:
                self.emit(f"    {self.validate_expr(pty, pname)}")
            self.emit(f"    (let [req (bytes-new {req_size})]")
            self.emit("      (do")
            for pname, pty, _ in req_offsets:
                self.emit(f"        {self.encode_expr(pty, 'req', pname)}")
            if op.oneway:
                self.emit(f"        (ipc-call-oneway endpoint {op_idx} req)")
            else:
                self.emit(f"        (let [rep (ipc-call endpoint {op_idx} req)]")
                self.emit("          (do")
                self.emit(f"            (wire-require-len rep {rep_size})")
                if op.ret == VOID:
                    pass
                else:
                    dec = self.decode_at(op.ret, "rep", "0", 0)
                    self.emit(f"            (let [res {dec}]")
                    self.emit(f"              (do {self.validate_expr(op.ret, 'res')} res)")
                    self.emit("            )")
                self.emit("          )")
                self.emit("        )")
            self.emit("      )")
            self.emit("    )")
            self.emit("  )")
            self.emit(")")
            self.emit("")

            # --- server handler stub ---
            self.emit(f"(fn {server_name} [req bytes] -> bytes")
            self.emit("  (do")
            self.emit(f"    (wire-require-len req {req_size})")
            if op.params:
                bindings = []
                for pname, pty, o in req_offsets:
                    bindings.append(f"{pname} {self.decode_at(pty, 'req', '0', o)}")
                self.emit("    (let [" + " ".join(bindings) + "]")
                self.emit("      (do")
                indent = "        "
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
                self.emit(f"{indent}(let [res {call_expr}]")
                self.emit(f"{indent}  (do")
                self.emit(f"{indent}    {self.validate_expr(op.ret, 'res')}")
                self.emit(f"{indent}    (let [out (bytes-new {rep_size})]")
                self.emit(f"{indent}      (do")
                self.emit(f"{indent}        {self.encode_expr(op.ret, 'out', 'res')}")
                self.emit(f"{indent}        out))))")
            if op.params:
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


def generate_stubs(checked: CheckedProgram, interface_names: Optional[Sequence[str]] = None) -> str:
    return StubGenerator(checked, interface_names).generate()


def generate_stubs_from_source(source: str, filename: str = "<input>",
                               interface_names: Optional[Sequence[str]] = None) -> str:
    prog = Program(source, filename)
    return generate_stubs(prog.checked, interface_names)


def main(argv: List[str]) -> int:
    if len(argv) < 2:
        print("usage: ipcgen.py <file.cardl> [-o out.cardl] [--interface Name ...]", file=sys.stderr)
        return 2
    in_path = argv[1]
    args = argv[2:]
    out_path = None
    if "-o" in args:
        i = args.index("-o") + 1
        if i >= len(args):
            print("missing path after -o", file=sys.stderr)
            return 2
        out_path = args[i]
    names = None
    if "--interface" in args:
        names = []
        i = args.index("--interface") + 1
        while i < len(args) and not args[i].startswith("-"):
            names.append(args[i])
            i += 1
    try:
        src = Path(in_path).read_text(encoding="utf-8")
        out = generate_stubs_from_source(src, in_path, names)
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
