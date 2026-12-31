#!/usr/bin/env python3
"""Host-side C dispatch-table generator for Cardinal microkernel IPC IDL.

Reads a small, strict interface description file (.iface) and emits:

  * a C header with request/reply structs, opcode macros, server handler
    declarations, client stub prototypes and the dispatch-table declaration;
  * a C source file with client stubs, size-checking dispatch wrappers and
    the dispatch table itself.

Only the Python standard library is used. Output is deterministic (no
timestamps or machine-specific paths).

Usage:
    dispatchgen.py <input.iface> --header <out.h> --source <out.c>
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass, field as dataclass_field
from pathlib import Path
from typing import List, Optional, Tuple


# ---------------------------------------------------------------------------
# IDL data model
# ---------------------------------------------------------------------------


SCALAR_TYPES = {
    "u8": "uint8_t",
    "u16": "uint16_t",
    "u32": "uint32_t",
    "u64": "uint64_t",
    "i8": "int8_t",
    "i16": "int16_t",
    "i32": "int32_t",
    "i64": "int64_t",
    "bool": "bool",
    "cap": "ipc_cap_t",
}

# C size/alignment for each generated scalar type (x86_64/aarch64 SysV layout).
SCALAR_LAYOUT = {
    "uint8_t": (1, 1),
    "int8_t": (1, 1),
    "bool": (1, 1),
    "uint16_t": (2, 2),
    "int16_t": (2, 2),
    "uint32_t": (4, 4),
    "int32_t": (4, 4),
    "uint64_t": (8, 8),
    "int64_t": (8, 8),
    "ipc_cap_t": (8, 8),
}

SHARED_BUF_LAYOUT = (16, 8)

IPC_MAX_OPS = 256
UINT32_MAX = 0xFFFFFFFF

# C11 keywords are rejected as interface/op/field names so the generated code
# always compiles.
C_KEYWORDS = frozenset(
    {
        "auto", "break", "case", "char", "const", "continue", "default", "do",
        "double", "else", "enum", "extern", "float", "for", "goto", "if",
        "inline", "int", "long", "register", "restrict", "return", "short",
        "signed", "sizeof", "static", "struct", "switch", "typedef", "union",
        "unsigned", "void", "volatile", "while", "_Alignas", "_Alignof",
        "_Atomic", "_Bool", "_Complex", "_Generic", "_Imaginary", "_Noreturn",
        "_Static_assert", "_Thread_local",
    }
)

# Identifiers declared by the headers included by generated output, plus the
# SysIPC runtime API. Field names are struct members, but a field named after a
# macro would be expanded before compilation and a field named after a type is
# confusing/unsafe, so reject all of these.
RESERVED_IDENTIFIERS = frozenset(
    {
        # stdbool.h / stddef.h
        "bool", "true", "false",
        "NULL", "size_t", "ptrdiff_t", "max_align_t", "wchar_t", "offsetof",
        # stdint.h typedefs
        "int8_t", "int16_t", "int32_t", "int64_t",
        "uint8_t", "uint16_t", "uint32_t", "uint64_t",
        "int_least8_t", "int_least16_t", "int_least32_t", "int_least64_t",
        "uint_least8_t", "uint_least16_t", "uint_least32_t", "uint_least64_t",
        "int_fast8_t", "int_fast16_t", "int_fast32_t", "int_fast64_t",
        "uint_fast8_t", "uint_fast16_t", "uint_fast32_t", "uint_fast64_t",
        "intptr_t", "uintptr_t", "intmax_t", "uintmax_t",
        # stdint.h limit macros
        "INT8_MIN", "INT8_MAX", "UINT8_MAX",
        "INT16_MIN", "INT16_MAX", "UINT16_MAX",
        "INT32_MIN", "INT32_MAX", "UINT32_MAX",
        "INT64_MIN", "INT64_MAX", "UINT64_MAX",
        "INTPTR_MIN", "INTPTR_MAX", "UINTPTR_MAX",
        "INTMAX_MIN", "INTMAX_MAX", "UINTMAX_MAX",
        "PTRDIFF_MIN", "PTRDIFF_MAX", "SIZE_MAX", "WCHAR_MIN", "WCHAR_MAX",
        # cardinal/cs_error.h
        "cs_error",
        "CS_OK", "CS_UNKN", "CS_OUTOFMEM", "CS_INVALIDARG", "CS_DNE",
        "CS_EXISTS", "CS_FAILURE", "CS_TYPEMISMATCH", "CS_ALREADYMAPPED",
        "CS_NOMAPPING", "CS_CONTINUE",
        # SysIPC/ipc.h types, constants and runtime API
        "ipc_cap_t", "ipc_handler_fn", "ipc_dispatch_entry_t",
        "ipc_shared_buf_t",
        "IPC_CAP_INVALID", "IPC_CAP_QUALIFIER", "IPC_MUST_CHECK",
        "IPC_MAX_OPS", "IPC_MAX_NAME",
        "ipc_endpoint_create", "ipc_endpoint_lookup", "ipc_call",
        "ipc_call_oneway", "ipc_cap_release", "ipc_cap_is_valid",
        "ipc_region_create", "ipc_region_map", "ipc_region_cap_validate",
        "ipc_live_endpoint_count", "ipc_current_task_cap_count",
        # common/inc/types.h dialect macros/qualifiers and compiler macros
        "MUST_CHECK", "INTERRUPT", "CARDINAL_EXPORT", "CARDINAL_ENTRY",
        "PERCORE", "__user", "__kernel", "__shared", "__dma", "__mmio",
        "__TINYC__", "__ATOMIC_RELAXED", "__ATOMIC_CONSUME",
        "__ATOMIC_ACQUIRE", "__ATOMIC_RELEASE", "__ATOMIC_ACQ_REL",
        "__ATOMIC_SEQ_CST",
    }
)

IDENT_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")


class IDLError(Exception):
    """Raised when the IDL input is malformed or violates a constraint."""

    def __init__(self, message: str, line: Optional[int] = None):
        if line is not None:
            message = f"line {line}: {message}"
        super().__init__(message)


@dataclass(frozen=True)
class Field:
    direction: str  # "in" or "out"
    c_type: str     # e.g. "uint32_t" (for bytes fields: "uint8_t")
    name: str
    is_bytes: bool = False
    array_len: Optional[int] = None
    is_shared: bool = False
    line: int = dataclass_field(default=0, compare=False, repr=False)


def _struct_layout(fields: Tuple[Field, ...]) -> Tuple[int, int]:
    """Compute (size, alignment) for a generated C struct field list.

    Mirrors the natural alignment rules of the generated scalar/array/shared
    members. An empty field list still emits a uint8_t reserved member.
    """
    if not fields:
        return (1, 1)
    offset = 0
    max_align = 1
    for field in fields:
        if field.is_shared:
            size, align = SHARED_BUF_LAYOUT
        elif field.is_bytes:
            size = field.array_len or 0
            align = 1
        else:
            size, align = SCALAR_LAYOUT[field.c_type]
        offset = (offset + align - 1) & ~(align - 1)
        offset += size
        if align > max_align:
            max_align = align
    offset = (offset + max_align - 1) & ~(max_align - 1)
    return (offset, max_align)


def _struct_size(fields: Tuple[Field, ...]) -> int:
    """Compute the generated C struct size for a field list."""
    return _struct_layout(fields)[0]


@dataclass(frozen=True)
class Operation:
    name: str
    fields: Tuple[Field, ...]
    opcode: int
    oneway: bool = False

    @property
    def in_fields(self) -> Tuple[Field, ...]:
        return tuple(f for f in self.fields if f.direction == "in")

    @property
    def out_fields(self) -> Tuple[Field, ...]:
        return tuple(f for f in self.fields if f.direction == "out")


@dataclass(frozen=True)
class Interface:
    name: str
    version: int
    operations: Tuple[Operation, ...]


# ---------------------------------------------------------------------------
# Lexer
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class Token:
    kind: str   # "ident", "number", "punct", "eof"
    text: str
    line: int


_PUNCT = set("{}()[],;")


def tokenize(text: str) -> List[Token]:
    """Split IDL text into tokens, stripping comments and whitespace.

    A '#' starts a comment that runs to the end of the line.
    """
    tokens: List[Token] = []
    i = 0
    n = len(text)
    line = 1
    while i < n:
        ch = text[i]
        if ch == "\n":
            line += 1
            i += 1
        elif ch in " \t\r\f\v":
            i += 1
        elif ch == "#":
            while i < n and text[i] != "\n":
                i += 1
        elif ch.isascii() and (ch.isalpha() or ch == "_"):
            start = i
            while i < n and text[i].isascii() and (text[i].isalnum() or text[i] == "_"):
                i += 1
            tokens.append(Token("ident", text[start:i], line))
        elif ch.isascii() and ch.isdigit():
            start = i
            while i < n and text[i].isascii() and text[i].isdigit():
                i += 1
            tokens.append(Token("number", text[start:i], line))
        elif ch in _PUNCT:
            tokens.append(Token("punct", ch, line))
            i += 1
        else:
            raise IDLError(f"unexpected character {ch!r}", line)
    tokens.append(Token("eof", "", line))
    return tokens


# ---------------------------------------------------------------------------
# Parser
# ---------------------------------------------------------------------------


class Parser:
    """Recursive-descent parser for the strict IPC IDL grammar.

    file      := interface EOF
    interface := 'interface' IDENT 'version' NUMBER '{' op+ '}'
    op        := 'op' IDENT '(' field_list? ')' 'oneway'? ';'
    field     := direction ('shared')? (type IDENT | 'bytes' IDENT '[' NUMBER ']')
    direction := 'in' | 'out'
    """

    def __init__(self, tokens: List[Token]):
        self._tokens = tokens
        self._pos = 0
        self._prefix = ""
        self._upper = ""
        self._symbols: dict = {}

    def _register_generated_symbol(
        self, ident: str, description: str, tok: Token
    ) -> None:
        if ident in RESERVED_IDENTIFIERS:
            raise self._error(
                f"generated symbol collision: identifier {ident!r} "
                f"({description}) conflicts with a reserved runtime/header identifier",
                tok,
            )
        existing = self._symbols.get(ident)
        if existing is not None:
            raise self._error(
                f"generated symbol collision: identifier {ident!r} "
                f"({description}) conflicts with {existing}",
                tok,
            )
        self._symbols[ident] = description

    def _peek(self) -> Token:
        return self._tokens[self._pos]

    def _next(self) -> Token:
        tok = self._tokens[self._pos]
        self._pos += 1
        return tok

    def _error(self, message: str, tok: Optional[Token] = None) -> IDLError:
        tok = tok or self._peek()
        return IDLError(message, tok.line)

    def _expect_text(self, text: str) -> Token:
        tok = self._peek()
        if tok.kind == "eof" or tok.text != text:
            found = "end of file" if tok.kind == "eof" else repr(tok.text)
            raise self._error(f"expected {text!r}, found {found}", tok)
        return self._next()

    def _expect_kind(self, kind: str, what: str) -> Token:
        tok = self._peek()
        if tok.kind != kind:
            found = "end of file" if tok.kind == "eof" else repr(tok.text)
            raise self._error(f"expected {what}, found {found}", tok)
        return self._next()

    def _expect_identifier(self, what: str) -> Token:
        tok = self._expect_kind("ident", what)
        if not IDENT_RE.match(tok.text):
            raise self._error(f"invalid {what} {tok.text!r}", tok)
        if tok.text in C_KEYWORDS:
            raise self._error(f"{what} {tok.text!r} is a C keyword", tok)
        return tok

    def _expect_number(self, what: str) -> Tuple[int, Token]:
        tok = self._expect_kind("number", what)
        value = int(tok.text, 10)
        if value > UINT32_MAX:
            raise self._error(f"{what} {value} does not fit in uint32_t", tok)
        return value, tok

    def parse(self) -> Interface:
        if self._peek().kind == "eof":
            raise self._error("empty input: expected 'interface'")

        self._expect_text("interface")
        name_tok = self._expect_identifier("interface name")
        self._prefix = name_tok.text.lower()
        self._upper = name_tok.text.upper()
        self._symbols = {}

        self._expect_text("version")
        version, version_tok = self._expect_number("interface version")
        if version < 1:
            raise self._error("interface version must be >= 1", version_tok)
        self._expect_text("{")

        # Register the interface-wide generated identifiers before parsing ops
        # so per-op names collide against them as well.
        self._register_generated_symbol(
            f"CARDINAL_{self._upper}_DISPATCH_H", "header guard", name_tok
        )
        self._register_generated_symbol(
            f"{self._upper}_VERSION", "interface version macro", name_tok
        )
        self._register_generated_symbol(
            f"{self._upper}_DISPATCH_COUNT", "dispatch count macro", name_tok
        )
        self._register_generated_symbol(
            f"{self._prefix}_dispatch", "dispatch table", name_tok
        )

        operations: List[Operation] = []
        seen_ops = {}  # lowercased op name -> original, for symbol uniqueness

        while True:
            tok = self._peek()
            if tok.kind == "eof":
                raise self._error("unterminated interface: expected '}'", tok)
            if tok.kind == "punct" and tok.text == "}":
                self._next()
                break
            if len(operations) >= IPC_MAX_OPS:
                raise self._error(
                    f"interface {name_tok.text!r} declares more than "
                    f"{IPC_MAX_OPS} operations",
                    tok,
                )
            operations.append(self._parse_op(len(operations) + 1, seen_ops))

        if not operations:
            raise self._error(
                f"interface {name_tok.text!r} must declare at least one operation"
            )

        # Field names share the translation unit with generated macros/types;
        # reject any that would collide with a generated identifier.
        for op in operations:
            for field in op.fields:
                desc = self._symbols.get(field.name)
                if desc is not None:
                    raise IDLError(
                        f"field name {field.name!r} in operation {op.name!r} "
                        f"collides with generated identifier ({desc})",
                        field.line,
                    )

        tok = self._peek()
        if tok.kind != "eof":
            raise self._error(f"unexpected trailing token {tok.text!r}", tok)

        return Interface(name=name_tok.text, version=version, operations=tuple(operations))

    def _parse_op(self, opcode: int, seen_ops: dict) -> Operation:
        self._expect_text("op")
        name_tok = self._expect_identifier("operation name")
        op_name = name_tok.text

        # Generated C symbols lowercase the operation name, so reject names
        # that would collide after lowercasing (e.g. Foo vs foo).
        folded = op_name.lower()
        if folded in seen_ops:
            raise self._error(
                f"duplicate operation name {op_name!r} (conflicts with {seen_ops[folded]!r})",
                name_tok,
            )
        seen_ops[folded] = op_name

        op_lower = op_name.lower()
        op_upper = op_name.upper()

        self._expect_text("(")
        fields: List[Field] = []
        seen_fields = set()
        if not (self._peek().kind == "punct" and self._peek().text == ")"):
            fields.append(self._parse_field(op_name, seen_fields))
            while self._peek().kind == "punct" and self._peek().text == ",":
                self._next()
                fields.append(self._parse_field(op_name, seen_fields))
        self._expect_text(")")
        oneway = False
        oneway_tok = None
        if self._peek().kind == "ident" and self._peek().text == "oneway":
            oneway_tok = self._next()
            oneway = True
        self._expect_text(";")

        self._register_generated_symbol(
            f"{self._upper}_OP_{op_upper}",
            f"opcode macro for operation {op_name!r}",
            name_tok,
        )
        self._register_generated_symbol(
            f"{self._prefix}_{op_lower}_req_t",
            f"request struct for operation {op_name!r}",
            name_tok,
        )
        if not oneway:
            self._register_generated_symbol(
                f"{self._prefix}_{op_lower}_rep_t",
                f"reply struct for operation {op_name!r}",
                name_tok,
            )
        self._register_generated_symbol(
            f"{self._prefix}_{op_lower}_handler_t",
            f"handler typedef for operation {op_name!r}",
            name_tok,
        )
        self._register_generated_symbol(
            f"{self._prefix}_handle_{op_lower}",
            f"server handler declaration for operation {op_name!r}",
            name_tok,
        )
        self._register_generated_symbol(
            f"{self._prefix}_{op_lower}",
            f"client stub for operation {op_name!r}",
            name_tok,
        )
        self._register_generated_symbol(
            f"{self._prefix}_wrap_{op_lower}",
            f"dispatch wrapper for operation {op_name!r}",
            name_tok,
        )

        in_fields = tuple(f for f in fields if f.direction == "in")
        out_fields = tuple(f for f in fields if f.direction == "out")
        if oneway and out_fields:
            raise self._error(
                f"oneway operation {op_name!r} cannot have out fields",
                oneway_tok or name_tok,
            )
        if _struct_size(in_fields) > UINT32_MAX:
            raise self._error(
                f"operation {op_name!r} request size does not fit in uint32_t",
                name_tok,
            )
        if _struct_size(out_fields) > UINT32_MAX:
            raise self._error(
                f"operation {op_name!r} reply size does not fit in uint32_t",
                name_tok,
            )

        return Operation(name=op_name, fields=tuple(fields), opcode=opcode,
                         oneway=oneway)

    def _check_field_name(
        self, name_tok: Token, op_name: str, seen_fields: set
    ) -> None:
        if name_tok.text in seen_fields:
            raise self._error(
                f"duplicate field name {name_tok.text!r} in operation {op_name!r}",
                name_tok,
            )
        if name_tok.text in RESERVED_IDENTIFIERS:
            raise self._error(
                f"field name {name_tok.text!r} conflicts with a reserved "
                f"identifier from the generated includes",
                name_tok,
            )
        seen_fields.add(name_tok.text)

    def _parse_field(self, op_name: str, seen_fields: set) -> Field:
        dir_tok = self._peek()
        if dir_tok.kind != "ident" or dir_tok.text not in ("in", "out"):
            found = "end of file" if dir_tok.kind == "eof" else repr(dir_tok.text)
            raise self._error(f"expected 'in' or 'out', found {found}", dir_tok)
        self._next()
        direction = dir_tok.text

        is_shared = False
        if self._peek().kind == "ident" and self._peek().text == "shared":
            self._next()
            is_shared = True

        type_tok = self._expect_kind("ident", "field type or 'bytes'")
        if is_shared and type_tok.text != "bytes":
            raise self._error(
                f"'shared' is only supported on bytes fields, not {type_tok.text!r}",
                type_tok,
            )
        if type_tok.text == "bytes":
            name_tok = self._expect_identifier("field name")
            self._check_field_name(name_tok, op_name, seen_fields)
            self._expect_text("[")
            length, len_tok = self._expect_number("byte array length")
            if length < 1:
                raise self._error("byte array length must be >= 1", len_tok)
            self._expect_text("]")
            if is_shared:
                return Field(
                    direction=direction,
                    c_type="ipc_shared_buf_t",
                    name=name_tok.text,
                    array_len=length,
                    is_shared=True,
                    line=name_tok.line,
                )
            return Field(
                direction=direction,
                c_type="uint8_t",
                name=name_tok.text,
                is_bytes=True,
                array_len=length,
                line=name_tok.line,
            )

        if type_tok.text not in SCALAR_TYPES:
            raise self._error(
                f"unknown field type {type_tok.text!r} (expected one of: "
                f"{', '.join(sorted(SCALAR_TYPES))}, bytes)",
                type_tok,
            )
        name_tok = self._expect_identifier("field name")
        self._check_field_name(name_tok, op_name, seen_fields)
        return Field(
            direction=direction,
            c_type=SCALAR_TYPES[type_tok.text],
            name=name_tok.text,
            line=name_tok.line,
        )


def parse_idl(text: str) -> Interface:
    """Parse and validate an IDL document."""
    return Parser(tokenize(text)).parse()


# ---------------------------------------------------------------------------
# C code generation
# ---------------------------------------------------------------------------


_GENERATED_BANNER = (
    "/*\n"
    " * Generated by tools/dispatchgen/dispatchgen.py. Do not edit by hand.\n"
    " */\n"
)


def _symbol_prefix(interface: Interface) -> str:
    return interface.name.lower()


def _upper_name(interface: Interface) -> str:
    return interface.name.upper()


def _struct_name(prefix: str, op: Operation, kind: str) -> str:
    return f"{prefix}_{op.name.lower()}_{kind}_t"


def _field_decl(field: Field) -> str:
    if field.is_shared:
        return f"    {field.c_type} {field.name};"
    if field.is_bytes:
        return f"    {field.c_type} {field.name}[{field.array_len}];"
    return f"    {field.c_type} {field.name};"


def _emit_struct(prefix: str, op: Operation, kind: str, fields: Tuple[Field, ...]) -> List[str]:
    name = _struct_name(prefix, op, kind)
    size, align = _struct_layout(fields)
    lines = [f"typedef struct {name} {{"]
    if fields:
        lines.extend(_field_decl(f) for f in fields)
    else:
        # C does not allow empty structs; keep the layout non-empty so the
        # type is valid and sizeof() is well-defined.
        lines.append("    uint8_t reserved;")
    lines.append(f"}} {name};")
    lines.append(f'_Static_assert(sizeof({name}) == {size}, "{name} size");')
    lines.append(f'_Static_assert(_Alignof({name}) == {align}, "{name} align");')
    return lines


def generate_header(interface: Interface) -> str:
    """Render the generated C header for an interface."""
    upper = _upper_name(interface)
    prefix = _symbol_prefix(interface)
    guard = f"CARDINAL_{upper}_DISPATCH_H"

    lines: List[str] = [_GENERATED_BANNER.rstrip("\n"), ""]
    lines.append(f"#ifndef {guard}")
    lines.append(f"#define {guard}")
    lines.append("")
    lines.append("#include <stdint.h>")
    lines.append("#include <stdbool.h>")
    lines.append("#include <stddef.h>")
    lines.append("")
    lines.append("#include <cardinal/cs_error.h>")
    lines.append('#include "SysIPC/ipc.h"')
    lines.append("")

    lines.append(f"#define {upper}_VERSION {interface.version}")
    lines.append("")

    # Opcode macros, assigned sequentially from 1 in declaration order.
    for op in interface.operations:
        lines.append(
            f"#define {upper}_OP_{op.name.upper()} {op.opcode}"
        )
    lines.append("")
    lines.append(f"#define {upper}_DISPATCH_COUNT {len(interface.operations)}")
    lines.append("")

    # Request/reply structs and per-op declarations.
    for op in interface.operations:
        op_lower = op.name.lower()
        req_t = _struct_name(prefix, op, "req")
        rep_t = _struct_name(prefix, op, "rep")

        lines.extend(_emit_struct(prefix, op, "req", op.in_fields))
        lines.append("")
        if not op.oneway:
            lines.extend(_emit_struct(prefix, op, "rep", op.out_fields))
            lines.append("")

        if op.oneway:
            lines.append(
                f"cs_error {prefix}_handle_{op_lower}(void *ctx, "
                f"const {req_t} *req);"
            )
            lines.append(
                f"typedef cs_error (*{prefix}_{op_lower}_handler_t)(void *ctx, "
                f"const {req_t} *req);"
            )
            lines.append("")
            lines.append(
                f"IPC_MUST_CHECK cs_error {prefix}_{op_lower}(ipc_cap_t cap, "
                f"const {req_t} *req);"
            )
        else:
            lines.append(
                f"cs_error {prefix}_handle_{op_lower}(void *ctx, "
                f"const {req_t} *req, {rep_t} *rep);"
            )
            lines.append(
                f"typedef cs_error (*{prefix}_{op_lower}_handler_t)(void *ctx, "
                f"const {req_t} *req, {rep_t} *rep);"
            )
            lines.append("")
            lines.append(
                f"IPC_MUST_CHECK cs_error {prefix}_{op_lower}(ipc_cap_t cap, "
                f"const {req_t} *req, {rep_t} *rep);"
            )
        lines.append("")

    lines.append(f"extern const ipc_dispatch_entry_t {prefix}_dispatch[];")
    lines.append("")
    lines.append(f"#endif /* {guard} */")
    lines.append("")
    return "\n".join(lines)


def generate_source(interface: Interface, header_basename: str) -> str:
    """Render the generated C source for an interface.

    header_basename is the header file name included by the source (e.g.
    "foo.h"); only the basename is embedded so output stays path-independent.
    """
    upper = _upper_name(interface)
    prefix = _symbol_prefix(interface)

    lines: List[str] = [_GENERATED_BANNER.rstrip("\n"), ""]
    lines.append(f'#include "{header_basename}"')
    lines.append("")

    def _cap_checks(fields, expr_prefix, indent):
        checks = []
        for field in fields:
            if field.direction != "in" or field.c_type != "ipc_cap_t":
                continue
            ref = f"{expr_prefix}->{field.name}"
            checks.append(
                f"{indent}if ({ref} != IPC_CAP_INVALID && !ipc_cap_is_valid({ref})) {{"
            )
            checks.append(f"{indent}    return CS_INVALIDARG;")
            checks.append(f"{indent}}}")
        return checks

    def _shared_checks(fields, expr_prefix, indent):
        checks = []
        for field in fields:
            if not field.is_shared:
                continue
            max_len = field.array_len
            ref = f"{expr_prefix}->{field.name}"
            checks.append(
                f"{indent}if ({ref}.len > {ref}.max_len || "
                f"{ref}.len > {max_len}u || {ref}.max_len > {max_len}u || "
                f"({ref}.len > 0 && !ipc_region_cap_validate({ref}.cap, {ref}.max_len))) {{"
            )
            checks.append(f"{indent}    return CS_INVALIDARG;")
            checks.append(f"{indent}}}")
        return checks

    # Client stubs.
    for op in interface.operations:
        op_lower = op.name.lower()
        op_upper = op.name.upper()
        req_t = _struct_name(prefix, op, "req")
        rep_t = _struct_name(prefix, op, "rep")
        fn = f"{prefix}_{op_lower}"

        if op.oneway:
            lines.append(
                f"cs_error {fn}(ipc_cap_t cap, const {req_t} *req) {{"
            )
            lines.append("    if (req == NULL) {")
            lines.append("        return CS_INVALIDARG;")
            lines.append("    }")
            lines.extend(_cap_checks(op.in_fields, "req", "    "))
            lines.extend(_shared_checks(op.in_fields, "req", "    "))
            lines.append(
                f"    return ipc_call_oneway(cap, {upper}_OP_{op_upper}, req, "
                f"(uint32_t)sizeof(*req));"
            )
            lines.append("}")
        else:
            lines.append(
                f"cs_error {fn}(ipc_cap_t cap, const {req_t} *req, {rep_t} *rep) {{"
            )
            lines.append("    if (req == NULL || rep == NULL) {")
            lines.append("        return CS_INVALIDARG;")
            lines.append("    }")
            lines.extend(_cap_checks(op.in_fields, "req", "    "))
            lines.extend(_shared_checks(op.in_fields, "req", "    "))
            out_shared = _shared_checks(op.out_fields, "rep", "    ")
            if out_shared:
                lines.append(
                    f"    cs_error _err = ipc_call(cap, {upper}_OP_{op_upper}, req, "
                    f"(uint32_t)sizeof(*req), rep, (uint32_t)sizeof(*rep));"
                )
                lines.append("    if (_err == CS_OK) {")
                lines.extend(_shared_checks(op.out_fields, "rep", "        "))
                lines.append("    }")
                lines.append("    return _err;")
            else:
                lines.append(
                    f"    return ipc_call(cap, {upper}_OP_{op_upper}, req, "
                    f"(uint32_t)sizeof(*req), rep, (uint32_t)sizeof(*rep));"
                )
            lines.append("}")
        lines.append("")

    # Dispatch wrappers. These adapt the generic IPC handler ABI to the typed
    # server handler and reject messages whose sizes do not match the IDL.
    for op in interface.operations:
        op_lower = op.name.lower()
        req_t = _struct_name(prefix, op, "req")
        rep_t = _struct_name(prefix, op, "rep")
        wrapper = f"{prefix}_wrap_{op_lower}"

        lines.append(
            f"static cs_error {wrapper}(void *ctx, const void *req, "
            f"uint32_t req_len, void *rep, uint32_t rep_len) {{"
        )
        if op.oneway:
            lines.append("    (void)rep;")
            lines.append("    if (req == NULL) {")
            lines.append("        return CS_INVALIDARG;")
            lines.append("    }")
            lines.append(
                f"    if (req_len != (uint32_t)sizeof({req_t}) || rep_len != 0) {{"
            )
            lines.append("        return CS_INVALIDARG;")
            lines.append("    }")
            lines.extend(_cap_checks(
                op.in_fields, f"((const {req_t} *)req)", "    "))
            lines.extend(_shared_checks(
                op.in_fields, f"((const {req_t} *)req)", "    "))
            lines.append(
                f"    return {prefix}_handle_{op_lower}(ctx, "
                f"(const {req_t} *)req);"
            )
            lines.append("}")
        else:
            lines.append("    if (req == NULL || rep == NULL) {")
            lines.append("        return CS_INVALIDARG;")
            lines.append("    }")
            lines.append(
                f"    if (req_len != (uint32_t)sizeof({req_t}) || "
                f"rep_len != (uint32_t)sizeof({rep_t})) {{"
            )
            lines.append("        return CS_INVALIDARG;")
            lines.append("    }")
            in_caps = _cap_checks(
                op.in_fields, f"((const {req_t} *)req)", "    ")
            in_shared = _shared_checks(
                op.in_fields, f"((const {req_t} *)req)", "    ")
            out_shared = _shared_checks(
                op.out_fields, f"(({rep_t} *)rep)", "    ")
            lines.extend(in_caps)
            lines.extend(in_shared)
            if out_shared:
                lines.append(
                    f"    cs_error _err = {prefix}_handle_{op_lower}(ctx, "
                    f"(const {req_t} *)req, ({rep_t} *)rep);"
                )
                lines.append("    if (_err == CS_OK) {")
                lines.extend(_shared_checks(
                    op.out_fields, f"(({rep_t} *)rep)", "        "))
                lines.append("    }")
                lines.append("    return _err;")
            else:
                lines.append(
                    f"    return {prefix}_handle_{op_lower}(ctx, "
                    f"(const {req_t} *)req, ({rep_t} *)rep);"
                )
            lines.append("}")
        lines.append("")

    # Dispatch table, in opcode order.
    lines.append(f"const ipc_dispatch_entry_t {prefix}_dispatch[] = {{")
    for op in interface.operations:
        op_lower = op.name.lower()
        op_upper = op.name.upper()
        req_t = _struct_name(prefix, op, "req")
        rep_t = _struct_name(prefix, op, "rep")
        lines.append("    {")
        lines.append(f"        .op = {upper}_OP_{op_upper},")
        lines.append(f"        .req_size = (uint32_t)sizeof({req_t}),")
        if op.oneway:
            lines.append("        .rep_size = 0,")
            lines.append("        .oneway = 1,")
        else:
            lines.append(f"        .rep_size = (uint32_t)sizeof({rep_t}),")
        lines.append(f"        .handler = {prefix}_wrap_{op_lower},")
        lines.append("    },")
    lines.append("};")
    lines.append("")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def generate_from_text(
    text: str, header_basename: str
) -> Tuple[Interface, str, str]:
    """Parse IDL text and return (interface, header_text, source_text)."""
    interface = parse_idl(text)
    return (
        interface,
        generate_header(interface),
        generate_source(interface, header_basename),
    )


def _write_output(path: Path, content: str) -> None:
    path.write_text(content, encoding="utf-8", newline="\n")


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate C dispatch table, structs and client stubs from an IPC IDL file."
    )
    parser.add_argument("input", type=Path, help="input .iface IDL file")
    parser.add_argument("--header", required=True, type=Path, help="output C header path")
    parser.add_argument("--source", required=True, type=Path, help="output C source path")
    args = parser.parse_args(argv)

    try:
        text = args.input.read_text(encoding="utf-8")
    except OSError as exc:
        print(f"dispatchgen: cannot read {args.input}: {exc}", file=sys.stderr)
        return 1

    try:
        _, header_text, source_text = generate_from_text(text, args.header.name)
    except IDLError as exc:
        print(f"dispatchgen: {args.input}: {exc}", file=sys.stderr)
        return 1

    try:
        _write_output(args.header, header_text)
        _write_output(args.source, source_text)
    except OSError as exc:
        print(f"dispatchgen: cannot write output: {exc}", file=sys.stderr)
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
