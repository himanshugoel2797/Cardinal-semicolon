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
from dataclasses import dataclass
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
}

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


@dataclass(frozen=True)
class Operation:
    name: str
    fields: Tuple[Field, ...]
    opcode: int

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
    op        := 'op' IDENT '(' field_list? ')' ';'
    field     := direction (type IDENT | 'bytes' IDENT '[' NUMBER ']')
    direction := 'in' | 'out'
    """

    def __init__(self, tokens: List[Token]):
        self._tokens = tokens
        self._pos = 0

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
        if value > 0xFFFFFFFF:
            raise self._error(f"{what} {value} does not fit in 32 bits", tok)
        return value, tok

    def parse(self) -> Interface:
        if self._peek().kind == "eof":
            raise self._error("empty input: expected 'interface'")

        self._expect_text("interface")
        name_tok = self._expect_identifier("interface name")
        self._expect_text("version")
        version, version_tok = self._expect_number("interface version")
        if version < 1:
            raise self._error("interface version must be >= 1", version_tok)
        self._expect_text("{")

        operations: List[Operation] = []
        seen_ops = {}  # lowercased op name -> original, for symbol uniqueness

        while True:
            tok = self._peek()
            if tok.kind == "eof":
                raise self._error("unterminated interface: expected '}'", tok)
            if tok.kind == "punct" and tok.text == "}":
                self._next()
                break
            operations.append(self._parse_op(len(operations) + 1, seen_ops))

        if not operations:
            raise self._error(
                f"interface {name_tok.text!r} must declare at least one operation"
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

        self._expect_text("(")
        fields: List[Field] = []
        seen_fields = set()
        if not (self._peek().kind == "punct" and self._peek().text == ")"):
            fields.append(self._parse_field(op_name, seen_fields))
            while self._peek().kind == "punct" and self._peek().text == ",":
                self._next()
                fields.append(self._parse_field(op_name, seen_fields))
        self._expect_text(")")
        self._expect_text(";")

        return Operation(name=op_name, fields=tuple(fields), opcode=opcode)

    def _check_field_name(
        self, name_tok: Token, op_name: str, seen_fields: set
    ) -> None:
        if name_tok.text in seen_fields:
            raise self._error(
                f"duplicate field name {name_tok.text!r} in operation {op_name!r}",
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

        type_tok = self._expect_kind("ident", "field type or 'bytes'")
        if type_tok.text == "bytes":
            name_tok = self._expect_identifier("field name")
            self._check_field_name(name_tok, op_name, seen_fields)
            self._expect_text("[")
            length, len_tok = self._expect_number("byte array length")
            if length < 1:
                raise self._error("byte array length must be >= 1", len_tok)
            self._expect_text("]")
            return Field(
                direction=direction,
                c_type="uint8_t",
                name=name_tok.text,
                is_bytes=True,
                array_len=length,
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
    if field.is_bytes:
        return f"    {field.c_type} {field.name}[{field.array_len}];"
    return f"    {field.c_type} {field.name};"


def _emit_struct(prefix: str, op: Operation, kind: str, fields: Tuple[Field, ...]) -> List[str]:
    name = _struct_name(prefix, op, kind)
    lines = [f"typedef struct {name} {{"]
    if fields:
        lines.extend(_field_decl(f) for f in fields)
    else:
        # C does not allow empty structs; keep the layout non-empty so the
        # type is valid and sizeof() is well-defined.
        lines.append("    uint8_t reserved;")
    lines.append(f"}} {name};")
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
        lines.extend(_emit_struct(prefix, op, "rep", op.out_fields))
        lines.append("")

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
            f"cs_error {prefix}_{op_lower}(ipc_cap_t cap, "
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

    # Client stubs.
    for op in interface.operations:
        op_lower = op.name.lower()
        op_upper = op.name.upper()
        req_t = _struct_name(prefix, op, "req")
        rep_t = _struct_name(prefix, op, "rep")
        fn = f"{prefix}_{op_lower}"

        lines.append(
            f"cs_error {fn}(ipc_cap_t cap, const {req_t} *req, {rep_t} *rep) {{"
        )
        lines.append("    if (req == NULL || rep == NULL) {")
        lines.append("        return CS_INVALIDARG;")
        lines.append("    }")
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
        lines.append("    if (req == NULL || rep == NULL) {")
        lines.append("        return CS_INVALIDARG;")
        lines.append("    }")
        lines.append(
            f"    if (req_len != (uint32_t)sizeof({req_t}) || "
            f"rep_len != (uint32_t)sizeof({rep_t})) {{"
        )
        lines.append("        return CS_INVALIDARG;")
        lines.append("    }")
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
