#!/usr/bin/env python3
"""Cardinal Lisp v0 reference interpreter.

A small, statically typed, s-expression systems language prototype:
  * no user macros, no preprocessor, no GC
  * explicit types, floats (f32/f64), structs, enums, match
  * no infix syntax; Lisp core forms only
  * deterministic evaluation suitable as a reference for a later compiler

Usage:
    python3 tools/cardinal_lisp/interpreter.py file.cardl [--check]
"""

from __future__ import annotations

import math
import re
import struct
import sys
from dataclasses import dataclass, field
from typing import Any, Dict, List, Optional, Sequence, Set, Tuple

# When this file is executed as a script, make lazy imports of `interpreter`
# (e.g. descriptors.py) resolve to the already-running module so type classes
# are not duplicated under __main__ and interpreter.
if __name__ == "__main__":
    sys.modules.setdefault("interpreter", sys.modules[__name__])


# ---------------------------------------------------------------------------
# Errors
# ---------------------------------------------------------------------------


class CardinalError(Exception):
    line: int
    col: int

    def __init__(self, message: str, line: int = 0, col: int = 0):
        super().__init__(message)
        self.message = message
        self.line = line
        self.col = col

    def __str__(self) -> str:
        if self.line > 0:
            return f"{self.message} (line {self.line}, col {self.col})"
        return self.message


class ParseError(CardinalError):
    pass


class TypeError_(CardinalError):
    pass


class RuntimeError_(CardinalError):
    pass


# ---------------------------------------------------------------------------
# S-expression nodes
# ---------------------------------------------------------------------------


class Symbol(str):
    line: int = 0
    col: int = 0

    def __new__(cls, value: str, line: int = 0, col: int = 0):
        obj = super().__new__(cls, value)
        obj.line = line
        obj.col = col
        return obj


class SList(list):
    line: int = 0
    col: int = 0

    def __init__(self, items=(), line: int = 0, col: int = 0):
        super().__init__(items)
        self.line = line
        self.col = col


class SVector(list):
    line: int = 0
    col: int = 0

    def __init__(self, items=(), line: int = 0, col: int = 0):
        super().__init__(items)
        self.line = line
        self.col = col


def form_line(x: Any) -> int:
    return getattr(x, "line", 0)


def form_col(x: Any) -> int:
    return getattr(x, "col", 0)


# ---------------------------------------------------------------------------
# Lexer / parser
# ---------------------------------------------------------------------------


_NUM_RE = re.compile(
    r"[+-]?(?:"
    r"0[xX][0-9a-fA-F]+"
    r"|(?:\d+\.\d*|\.\d+|\d+)(?:[eE][+-]?\d+)?"
    r")"
)


def _is_delim(ch: str) -> bool:
    return ch.isspace() or ch in "()[]\";"


class Parser:
    def __init__(self, source: str, filename: str = "<input>"):
        self.src = source
        self.filename = filename
        self.i = 0
        self.line = 1
        self.col = 1

    def error(self, msg: str) -> ParseError:
        return ParseError(f"{self.filename}:{self.line}:{self.col}: {msg}", self.line, self.col)

    def advance(self) -> str:
        ch = self.src[self.i]
        self.i += 1
        if ch == "\n":
            self.line += 1
            self.col = 1
        else:
            self.col += 1
        return ch

    def skip_ws_comments(self) -> None:
        while self.i < len(self.src):
            ch = self.src[self.i]
            if ch.isspace():
                self.advance()
                continue
            if ch == ";":
                while self.i < len(self.src) and self.src[self.i] != "\n":
                    self.advance()
                continue
            if self.src.startswith("#|", self.i):
                self.advance()
                self.advance()
                depth = 1
                while self.i < len(self.src) and depth > 0:
                    if self.src.startswith("#|", self.i):
                        self.advance()
                        self.advance()
                        depth += 1
                    elif self.src.startswith("|#", self.i):
                        self.advance()
                        self.advance()
                        depth -= 1
                    else:
                        self.advance()
                if depth != 0:
                    raise self.error("unterminated block comment")
                continue
            break

    def parse_all(self) -> List[Any]:
        forms: List[Any] = []
        self.skip_ws_comments()
        while self.i < len(self.src):
            forms.append(self.parse_form())
            self.skip_ws_comments()
        return forms

    def parse_form(self) -> Any:
        self.skip_ws_comments()
        if self.i >= len(self.src):
            raise self.error("unexpected end of input")
        ch = self.src[self.i]
        line, col = self.line, self.col
        if ch == "(":
            return self.parse_seq("(", ")", SList, line, col)
        if ch == "[":
            return self.parse_seq("[", "]", SVector, line, col)
        if ch in ")]":
            raise self.error(f"unexpected '{ch}'")
        if ch == '"':
            return self.parse_string(line, col)
        # number?
        m = _NUM_RE.match(self.src, self.i)
        if m is not None:
            text = m.group(0)
            # A bare "+"/"-" is a symbol, not a number.
            if text not in ("+", "-"):
                for _ in text:
                    self.advance()
                low = text.lower()
                if low.startswith(("0x", "+0x", "-0x")):
                    return int(text, 16)
                if any(c in text for c in ".eE"):
                    return float(text)
                return int(text, 10)
        start = self.i
        while self.i < len(self.src) and not _is_delim(self.src[self.i]):
            self.advance()
        text = self.src[start:self.i]
        if not text:
            raise self.error("expected token")
        if text == "true":
            return True
        if text == "false":
            return False
        return Symbol(text, line, col)

    def parse_seq(self, open_ch: str, close_ch: str, cls, line: int, col: int) -> Any:
        assert self.src[self.i] == open_ch
        self.advance()
        items: List[Any] = []
        while True:
            self.skip_ws_comments()
            if self.i >= len(self.src):
                raise self.error(f"unterminated {open_ch}")
            if self.src[self.i] == close_ch:
                self.advance()
                return cls(items, line, col)
            if self.src[self.i] in ")]":
                raise self.error(f"mismatched delimiter '{self.src[self.i]}'")
            items.append(self.parse_form())

    def parse_string(self, line: int, col: int) -> str:
        assert self.src[self.i] == '"'
        self.advance()
        out: List[str] = []
        while self.i < len(self.src):
            ch = self.advance()
            if ch == '"':
                return "".join(out)
            if ch == "\\":
                if self.i >= len(self.src):
                    raise self.error("unterminated string escape")
                esc = self.advance()
                if esc == "n":
                    out.append("\n")
                elif esc == "t":
                    out.append("\t")
                elif esc == "r":
                    out.append("\r")
                elif esc == "0":
                    out.append("\0")
                elif esc == "\\":
                    out.append("\\")
                elif esc == '"':
                    out.append('"')
                elif esc == "x":
                    hx = ""
                    for _ in range(2):
                        if self.i >= len(self.src):
                            raise self.error("bad \\x escape")
                        hx += self.advance()
                    try:
                        out.append(chr(int(hx, 16)))
                    except ValueError:
                        raise self.error("bad \\x escape")
                else:
                    raise self.error(f"unknown escape \\{esc}")
            else:
                out.append(ch)
        raise self.error("unterminated string")


# ---------------------------------------------------------------------------
# Types
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class PrimType:
    name: str

    def __str__(self) -> str:
        return self.name


@dataclass(frozen=True)
class StructType:
    name: str

    def __str__(self) -> str:
        return self.name


@dataclass(frozen=True)
class EnumType:
    name: str

    def __str__(self) -> str:
        return self.name


Type = Any  # PrimType | StructType | EnumType

VOID = PrimType("void")
BOOL = PrimType("bool")
I8 = PrimType("i8")
I16 = PrimType("i16")
I32 = PrimType("i32")
I64 = PrimType("i64")
U8 = PrimType("u8")
U16 = PrimType("u16")
U32 = PrimType("u32")
U64 = PrimType("u64")
USIZE = PrimType("usize")
F32 = PrimType("f32")
F64 = PrimType("f64")
STR = PrimType("str")
BYTES = PrimType("bytes")
CAP = PrimType("cap")
NEVER = PrimType("never")


@dataclass(frozen=True)
class VecType:
    elem: Type

    def __str__(self) -> str:
        return f"(vec {self.elem})"


PRIM_TYPES: Dict[str, PrimType] = {
    "void": VOID,
    "bool": BOOL,
    "i8": I8,
    "i16": I16,
    "i32": I32,
    "i64": I64,
    "u8": U8,
    "u16": U16,
    "u32": U32,
    "u64": U64,
    "usize": USIZE,
    "f32": F32,
    "f64": F64,
    "str": STR,
    "bytes": BYTES,
    "cap": CAP,
}

INT_TYPES = {I8, I16, I32, I64, U8, U16, U32, U64, USIZE}
SIGNED_INT_TYPES = {I8, I16, I32, I64}
UNSIGNED_INT_TYPES = {U8, U16, U32, U64, USIZE}
FLOAT_TYPES = {F32, F64}
NUMERIC_TYPES = INT_TYPES | FLOAT_TYPES


def is_int_type(t: Type) -> bool:
    return t in INT_TYPES


def is_float_type(t: Type) -> bool:
    return t in FLOAT_TYPES


def is_numeric_type(t: Type) -> bool:
    return t in NUMERIC_TYPES


def int_bits(t: PrimType) -> int:
    return {"i8": 8, "i16": 16, "i32": 32, "i64": 64,
            "u8": 8, "u16": 16, "u32": 32, "u64": 64, "usize": 64}[t.name]


def wrap_int(v: int, t: PrimType) -> int:
    bits = int_bits(t)
    mask = (1 << bits) - 1
    v &= mask
    if t in SIGNED_INT_TYPES and v & (1 << (bits - 1)):
        v -= 1 << bits
    return v


class F32Value(float):
    """f32 value that remembers its exact 32-bit pattern.

    Python floats are doubles, and converting a signaling NaN through a double
    can quiet its payload. Keeping the original f32 bits lets bitcasts preserve
    them even when the numeric double view is quieted.
    """
    __slots__ = ("bits",)

    def __new__(cls, value: float, bits: int):
        obj = super().__new__(cls, value)
        obj.bits = bits & 0xFFFFFFFF
        return obj


def f32_from_bits(bits: int) -> F32Value:
    bits &= 0xFFFFFFFF
    val = struct.unpack("<f", struct.pack("<I", bits))[0]
    return F32Value(val, bits)


def wrap_float(v: float, t: PrimType) -> float:
    if t == F32:
        if isinstance(v, F32Value):
            return v
        try:
            packed = struct.pack("<f", v)
            bits = struct.unpack("<I", packed)[0]
            val = struct.unpack("<f", packed)[0]
            return F32Value(val, bits)
        except OverflowError:
            val = math.copysign(math.inf, v)
            bits = 0xFF800000 if val < 0 else 0x7F800000
            return F32Value(val, bits)
    return float(v)


def type_name(t: Type) -> str:
    return str(t)


# ---------------------------------------------------------------------------
# Program definitions / type checker
# ---------------------------------------------------------------------------


@dataclass
class FieldDef:
    name: str
    ty: Type


@dataclass
class StructDef:
    name: str
    fields: List[FieldDef]


@dataclass
class VariantDef:
    name: str
    payload: Optional[Type]


@dataclass
class EnumDef:
    name: str
    variants: List[VariantDef]


@dataclass
class FnDef:
    name: str
    params: List[Tuple[str, Type]]
    ret: Type
    body: List[Any]
    line: int
    mut_params: Set[str] = field(default_factory=set)


@dataclass
class ExternDef:
    name: str
    module: str
    params: List[Tuple[str, Type]]
    ret: Type
    line: int


@dataclass
class InterfaceOpDef:
    name: str
    params: List[Tuple[str, Type]]
    ret: Type
    oneway: bool
    line: int


@dataclass
class InterfaceDef:
    name: str
    ops: List[InterfaceOpDef]
    line: int


class TypeEnv:
    def __init__(self, parent: Optional["TypeEnv"] = None):
        self.parent = parent
        self.vars: Dict[str, Type] = {}
        self.mutable: Dict[str, bool] = {}

    def define(self, name: str, ty: Type, mutable: bool = False) -> None:
        if name in self.vars:
            raise TypeError_(f"duplicate local binding '{name}'")
        self.vars[name] = ty
        self.mutable[name] = mutable

    def lookup(self, name: str) -> Optional[Type]:
        env: Optional[TypeEnv] = self
        while env is not None:
            if name in env.vars:
                return env.vars[name]
            env = env.parent
        return None

    def is_mutable(self, name: str) -> bool:
        env: Optional[TypeEnv] = self
        while env is not None:
            if name in env.vars:
                return env.mutable.get(name, False)
            env = env.parent
        return False

    def child(self) -> "TypeEnv":
        return TypeEnv(self)


class CheckedProgram:
    def __init__(self):
        self.module: Optional[str] = None
        self.imports: List[str] = []
        self.exports: List[str] = []
        self.structs: Dict[str, StructDef] = {}
        self.enums: Dict[str, EnumDef] = {}
        self.functions: Dict[str, FnDef] = {}
        self.externs: Dict[str, ExternDef] = {}
        self.interfaces: Dict[str, InterfaceDef] = {}
        self.reflect_enabled: bool = False
        self.type_names: Dict[str, Type] = {}
        self.node_types: Dict[int, Type] = {}


class TypeChecker:
    def __init__(self, forms: List[Any]):
        self.forms = forms
        self.prog = CheckedProgram()
        self.loop_depth = 0

    def err(self, msg: str, node: Any) -> TypeError_:
        return TypeError_(msg, form_line(node), form_col(node))

    def parse_type(self, node: Any) -> Type:
        if isinstance(node, Symbol):
            if node in PRIM_TYPES:
                return PRIM_TYPES[node]
            if node in self.prog.type_names:
                return self.prog.type_names[node]
            raise self.err(f"unknown type '{node}'", node)
        if isinstance(node, SList) and node and isinstance(node[0], Symbol):
            if node[0] == "vec" and len(node) == 2:
                return VecType(self.parse_type(node[1]))
            raise self.err(f"unsupported type constructor '{node[0]}' in v0", node)
        raise self.err("invalid type expression", node)

    def check(self) -> CheckedProgram:
        # First pass: collect module/import/export/type declarations.
        type_forms: List[Any] = []
        fn_forms: List[Any] = []
        extern_forms: List[Any] = []
        interface_forms: List[Any] = []
        for form in self.forms:
            if not isinstance(form, SList) or not form:
                raise self.err("top-level form must be a non-empty list", form)
            head = form[0]
            if not isinstance(head, Symbol):
                raise self.err("top-level form must start with a symbol", form)
            if head == "module":
                if len(form) != 2 or not isinstance(form[1], Symbol):
                    raise self.err("(module name)", form)
                self.prog.module = str(form[1])
            elif head == "import":
                for imp in form[1:]:
                    if not isinstance(imp, Symbol):
                        raise self.err("(import module-name ...)", form)
                    self.prog.imports.append(str(imp))
            elif head == "export":
                for exp in form[1:]:
                    if not isinstance(exp, Symbol):
                        raise self.err("(export name ...)", form)
                    self.prog.exports.append(str(exp))
            elif head == "type":
                type_forms.append(form)
            elif head == "fn":
                fn_forms.append(form)
            elif head == "extern":
                extern_forms.append(form)
            elif head == "interface":
                interface_forms.append(form)
            elif head == "reflect":
                if len(form) != 1:
                    raise self.err("(reflect) takes no arguments", form)
                self.prog.reflect_enabled = True
            elif head == "macro":
                raise self.err("user macros are not available in Cardinal Lisp v0", form)
            else:
                raise self.err(f"unsupported top-level form '{head}'", form)

        # Register type names first so recursive struct/enum references work.
        for form in type_forms:
            if len(form) != 3 or not isinstance(form[1], Symbol):
                raise self.err("(type Name (struct ...)) or (type Name (enum ...))", form)
            name = str(form[1])
            if name in PRIM_TYPES or name in self.prog.type_names:
                raise self.err(f"duplicate or reserved type name '{name}'", form)
            body = form[2]
            if not isinstance(body, SList) or not body:
                raise self.err("type body must be (struct ...) or (enum ...)", body)
            kind = body[0]
            if kind == "struct":
                self.prog.type_names[name] = StructType(name)
                self.prog.structs[name] = StructDef(name, [])
            elif kind == "enum":
                self.prog.type_names[name] = EnumType(name)
                self.prog.enums[name] = EnumDef(name, [])
            else:
                raise self.err("type body must be (struct ...) or (enum ...)", body)

        for form in type_forms:
            name = str(form[1])
            body = form[2]
            kind = body[0]
            if kind == "struct":
                fields: List[FieldDef] = []
                seen = set()
                for f in body[1:]:
                    if not isinstance(f, SVector) or len(f) != 2 or not isinstance(f[0], Symbol):
                        raise self.err("struct field must be [name type]", f)
                    fname = str(f[0])
                    if fname in seen:
                        raise self.err(f"duplicate field '{fname}' in struct '{name}'", f)
                    seen.add(fname)
                    fields.append(FieldDef(fname, self.parse_type(f[1])))
                self.prog.structs[name] = StructDef(name, fields)
            else:
                variants: List[VariantDef] = []
                seen = set()
                for v in body[1:]:
                    if not isinstance(v, SVector) or not v or not isinstance(v[0], Symbol):
                        raise self.err("enum variant must be [Name] or [Name type]", v)
                    vname = str(v[0])
                    if vname in seen:
                        raise self.err(f"duplicate variant '{vname}' in enum '{name}'", v)
                    seen.add(vname)
                    if len(v) == 1:
                        variants.append(VariantDef(vname, None))
                    elif len(v) == 2:
                        variants.append(VariantDef(vname, self.parse_type(v[1])))
                    else:
                        raise self.err("enum variant must be [Name] or [Name type]", v)
                self.prog.enums[name] = EnumDef(name, variants)

        # Register interfaces (compile-time reflection metadata; no codegen).
        for form in interface_forms:
            self.collect_interface(form)

        # Register function/extern signatures before checking bodies (recursion).
        for form in extern_forms:
            self.collect_extern(form)
        for form in fn_forms:
            self.collect_fn(form)
        for form in fn_forms:
            self.check_fn_body(form)
        return self.prog

    def collect_fn(self, form: Any) -> None:
        if len(form) < 4 or not isinstance(form[1], Symbol):
            raise self.err("(fn name [params...] -> return-type body...)", form)
        name = str(form[1])
        if name in self.prog.functions or name in self.prog.externs:
            raise self.err(f"duplicate function/extern '{name}'", form)
        params_node = form[2]
        if not isinstance(params_node, SVector):
            raise self.err("function parameters must be [name type ...] or [(mut name type) ...]", params_node)
        params: List[Tuple[str, Type]] = []
        mut_params: Set[str] = set()
        seen = set()
        i = 0
        while i < len(params_node):
            item = params_node[i]
            if isinstance(item, SList):
                if (len(item) != 3 or not isinstance(item[0], Symbol) or
                        item[0] != "mut" or not isinstance(item[1], Symbol)):
                    raise self.err("mutable parameter must be (mut name type)", item)
                pname_node = item[1]
                ptype_node = item[2]
                is_mut = True
                i += 1
            elif isinstance(item, Symbol):
                if i + 1 >= len(params_node):
                    raise self.err("function parameters must be [name type ...] pairs or (mut name type)", item)
                pname_node = item
                ptype_node = params_node[i + 1]
                if (isinstance(ptype_node, SList) and ptype_node and
                        isinstance(ptype_node[0], Symbol) and ptype_node[0] == "mut"):
                    raise self.err("mutable parameter must be (mut name type)", ptype_node)
                is_mut = False
                i += 2
            else:
                raise self.err("parameter must be name type or (mut name type)", item)
            pname = str(pname_node)
            if pname in seen:
                raise self.err(f"duplicate parameter '{pname}'", pname_node)
            seen.add(pname)
            params.append((pname, self.parse_type(ptype_node)))
            if is_mut:
                mut_params.add(pname)
        if not isinstance(form[3], Symbol) or form[3] != "->":
            raise self.err("expected '-> return-type' after parameters", form[3] if len(form) > 3 else form)
        if len(form) < 5:
            raise self.err("function needs a return type and body", form)
        ret = self.parse_type(form[4])
        body = form[5:]
        if not body:
            raise self.err("function body cannot be empty", form)
        self.prog.functions[name] = FnDef(name, params, ret, body, form_line(form), mut_params)

    def parse_params(self, params_node: Any, what: str) -> List[Tuple[str, Type]]:
        if not isinstance(params_node, SVector) or len(params_node) % 2 != 0:
            raise self.err(f"{what} parameters must be [name type ...] pairs", params_node)
        params: List[Tuple[str, Type]] = []
        seen = set()
        for i in range(0, len(params_node), 2):
            if isinstance(params_node[i], SList):
                raise self.err(f"mutable parameters are only allowed on functions, not {what}", params_node[i])
            if not isinstance(params_node[i], Symbol):
                raise self.err(f"{what} parameter name must be a symbol", params_node[i])
            if (isinstance(params_node[i + 1], SList) and params_node[i + 1] and
                    isinstance(params_node[i + 1][0], Symbol) and params_node[i + 1][0] == "mut"):
                raise self.err(f"mutable parameters are only allowed on functions, not {what}", params_node[i + 1])
            pname = str(params_node[i])
            if pname in seen:
                raise self.err(f"duplicate {what} parameter '{pname}'", params_node[i])
            seen.add(pname)
            params.append((pname, self.parse_type(params_node[i + 1])))
        return params

    def collect_interface(self, form: Any) -> None:
        if len(form) < 2 or not isinstance(form[1], Symbol):
            raise self.err("(interface Name (op ...) ...)", form)
        name = str(form[1])
        if name in self.prog.interfaces:
            raise self.err(f"duplicate interface '{name}'", form)
        if name in self.prog.type_names or name in PRIM_TYPES:
            raise self.err(f"interface name '{name}' conflicts with a type", form)
        ops: List[InterfaceOpDef] = []
        seen_ops = set()
        for clause in form[2:]:
            if not isinstance(clause, SList) or len(clause) < 3:
                raise self.err("interface member must be (op ...) or (oneway ...)", clause)
            kind = clause[0]
            if not isinstance(kind, Symbol) or kind not in ("op", "oneway"):
                raise self.err("interface member must be (op ...) or (oneway ...)", clause)
            if not isinstance(clause[1], Symbol):
                raise self.err("interface operation name must be a symbol", clause[1])
            op_name = str(clause[1])
            if op_name in seen_ops:
                raise self.err(f"duplicate operation '{op_name}' in interface '{name}'", clause)
            seen_ops.add(op_name)
            if kind == "oneway":
                if len(clause) != 3:
                    raise self.err("(oneway name [params...])", clause)
                params = self.parse_params(clause[2], f"interface {name}.{op_name}")
                ops.append(InterfaceOpDef(op_name, params, VOID, True, form_line(clause)))
            else:
                if len(clause) != 5:
                    raise self.err("(op name [params...] -> return-type)", clause)
                params = self.parse_params(clause[2], f"interface {name}.{op_name}")
                if not isinstance(clause[3], Symbol) or clause[3] != "->":
                    raise self.err("expected '-> return-type' in interface op", clause[3])
                ret = self.parse_type(clause[4])
                ops.append(InterfaceOpDef(op_name, params, ret, False, form_line(clause)))
        self.prog.interfaces[name] = InterfaceDef(name, ops, form_line(form))

    def collect_extern(self, form: Any) -> None:
        # (extern "module" name [params...] -> return-type)
        if len(form) != 6 or not isinstance(form[1], str) or isinstance(form[1], Symbol):
            raise self.err('(extern "module" name [params...] -> return-type)', form)
        if not isinstance(form[2], Symbol):
            raise self.err("extern name must be a symbol", form[2])
        name = str(form[2])
        if name in self.prog.functions or name in self.prog.externs:
            raise self.err(f"duplicate function/extern '{name}'", form)
        params_node = form[3]
        if not isinstance(params_node, SVector) or len(params_node) % 2 != 0:
            raise self.err("extern parameters must be [name type ...] pairs", params_node)
        params: List[Tuple[str, Type]] = []
        seen = set()
        for i in range(0, len(params_node), 2):
            if isinstance(params_node[i], SList):
                raise self.err("mutable parameters are only allowed on functions, not externs", params_node[i])
            if not isinstance(params_node[i], Symbol):
                raise self.err("extern parameter name must be a symbol", params_node[i])
            if (isinstance(params_node[i + 1], SList) and params_node[i + 1] and
                    isinstance(params_node[i + 1][0], Symbol) and params_node[i + 1][0] == "mut"):
                raise self.err("mutable parameters are only allowed on functions, not externs", params_node[i + 1])
            pname = str(params_node[i])
            if pname in seen:
                raise self.err(f"duplicate extern parameter '{pname}'", params_node[i])
            seen.add(pname)
            params.append((pname, self.parse_type(params_node[i + 1])))
        if not isinstance(form[4], Symbol) or form[4] != "->":
            raise self.err("expected '-> return-type' in extern", form[4])
        ret = self.parse_type(form[5])
        self.prog.externs[name] = ExternDef(name, str(form[1]), params, ret, form_line(form))

    def check_mutable_lvalue(self, node: Any, env: TypeEnv,
                             expected: Optional[Type] = None) -> Type:
        if isinstance(node, Symbol):
            name = str(node)
            ty = env.lookup(name)
            if ty is None:
                raise self.err(f"unknown variable '{name}'", node)
            if not env.is_mutable(name):
                raise self.err(
                    f"cannot mutate immutable binding '{name}' "
                    "(declare it with var or as a (mut name type) parameter)", node)
            if expected is not None and ty != expected:
                raise self.err(f"expected {type_name(expected)}, got {type_name(ty)}", node)
            return ty
        if (isinstance(node, SList) and len(node) == 3 and
                isinstance(node[0], Symbol) and node[0] == "field"):
            if not isinstance(node[2], Symbol):
                raise self.err("(field struct-expr field-name)", node)
            base_ty = self.check_mutable_lvalue(node[1], env)
            if not isinstance(base_ty, StructType):
                raise self.err(f"field access requires a struct, got {type_name(base_ty)}", node)
            sdef = self.prog.structs[base_ty.name]
            for f in sdef.fields:
                if f.name == str(node[2]):
                    if expected is not None and f.ty != expected:
                        raise self.err(f"expected {type_name(expected)}, got {type_name(f.ty)}", node)
                    return f.ty
            raise self.err(f"struct '{base_ty.name}' has no field '{node[2]}'", node)
        raise self.err("mutable target must be a mutable variable or a field path rooted at one", node)

    def check_fn_body(self, form: Any) -> None:
        name = str(form[1])
        fn = self.prog.functions[name]
        env = TypeEnv()
        for pname, pty in fn.params:
            env.define(pname, pty, pname in fn.mut_params)
        self._current_fn = fn
        self.loop_depth = 0
        body_ty = self.check_body(fn.body, env, fn.ret)
        if body_ty != fn.ret and body_ty != NEVER:
            raise self.err(
                f"function '{name}' returns {type_name(body_ty)}, expected {type_name(fn.ret)}",
                fn.body[-1] if fn.body else form,
            )

    def check_body(self, exprs: Sequence[Any], env: TypeEnv,
                   expected: Optional[Type] = None) -> Type:
        if not exprs:
            raise TypeError_("empty body")
        ty: Type = VOID
        for i, e in enumerate(exprs):
            last = i == len(exprs) - 1
            ty = self.check_expr(e, env, expected if last else None)
        return ty

    def is_int_literal(self, node: Any) -> bool:
        return isinstance(node, int) and not isinstance(node, bool)

    def is_float_literal(self, node: Any) -> bool:
        return isinstance(node, float)

    def check_expr(self, node: Any, env: TypeEnv, expected: Optional[Type] = None) -> Type:
        ty = self._check_expr(node, env, expected)
        self.prog.node_types[id(node)] = ty
        return ty

    def _check_expr(self, node: Any, env: TypeEnv, expected: Optional[Type] = None) -> Type:
        if isinstance(node, bool):
            if expected is not None and expected != BOOL:
                raise self.err(f"expected {type_name(expected)}, got bool", node)
            return BOOL
        if isinstance(node, int):
            if expected is not None:
                if expected not in INT_TYPES:
                    raise self.err(f"expected {type_name(expected)}, got integer literal", node)
                ty = expected
            else:
                ty = I64
            bits = int_bits(ty)
            if ty in SIGNED_INT_TYPES:
                lo, hi = -(1 << (bits - 1)), (1 << (bits - 1)) - 1
            else:
                lo, hi = 0, (1 << bits) - 1
            if node < lo or node > hi:
                raise self.err(f"integer literal {node} out of range for {type_name(ty)}", node)
            return ty
        if isinstance(node, float):
            if expected is not None:
                if expected not in FLOAT_TYPES:
                    raise self.err(f"expected {type_name(expected)}, got float literal", node)
                return expected
            return F64
        if isinstance(node, str) and not isinstance(node, Symbol):
            if expected is not None and expected != STR:
                raise self.err(f"expected {type_name(expected)}, got str", node)
            return STR
        if isinstance(node, Symbol):
            if node == "null":
                raise self.err("null is not supported in v0 (no pointer types yet)", node)
            ty = env.lookup(str(node))
            if ty is None:
                raise self.err(f"unknown variable '{node}'", node)
            if expected is not None and ty != expected:
                raise self.err(f"expected {type_name(expected)}, got {type_name(ty)}", node)
            return ty
        if isinstance(node, SVector):
            raise self.err("vectors are only valid in parameter/binding/pattern positions in v0", node)
        if not isinstance(node, SList) or not node:
            raise self.err("expected expression", node)

        head = node[0]
        if not isinstance(head, Symbol):
            raise self.err("expression head must be a symbol", head)
        h = str(head)

        if h in ("+", "-", "*", "/", "%"):
            return self.check_arith(h, node, env, expected)
        if h in ("<", "<=", ">", ">="):
            return self.check_compare(h, node, env)
        if h in ("==", "!="):
            return self.check_equality(h, node, env)
        if h in ("&&", "||"):
            if len(node) != 3:
                raise self.err(f"'{h}' expects 2 arguments", node)
            self.check_expr(node[1], env, BOOL)
            self.check_expr(node[2], env, BOOL)
            return BOOL
        if h == "!":
            if len(node) != 2:
                raise self.err("'!' expects 1 argument", node)
            self.check_expr(node[1], env, BOOL)
            return BOOL
        if h in ("&", "|", "^", "<<", ">>"):
            if len(node) != 3:
                raise self.err(f"'{h}' expects 2 arguments", node)
            lt, rt = self._binary_operand_types(node[1], node[2], env,
                                                expected if expected in INT_TYPES else None)
            if lt not in INT_TYPES or rt != lt:
                raise self.err(f"'{h}' requires matching integer operands, got {type_name(lt)} and {type_name(rt)}", node)
            return lt
        if h == "as":
            if len(node) != 3:
                raise self.err("(as expr type)", node)
            target = self.parse_type(node[2])
            src = self.check_expr(node[1], env, None)
            numeric_ok = src in NUMERIC_TYPES and target in NUMERIC_TYPES
            cap_ok = (src == CAP and target == U64) or (src == U64 and target == CAP)
            if not (numeric_ok or cap_ok):
                raise self.err(f"cannot cast {type_name(src)} to {type_name(target)}", node)
            if expected is not None and target != expected:
                raise self.err(f"expected {type_name(expected)}, got {type_name(target)}", node)
            return target
        if h == "let":
            return self.check_let(node, env, expected)
        if h == "var":
            return self.check_var(node, env)
        if h == "set!":
            if len(node) != 3 or not isinstance(node[1], Symbol):
                raise self.err("(set! name expr)", node)
            name = str(node[1])
            ty = env.lookup(name)
            if ty is None:
                raise self.err(f"unknown variable '{name}'", node[1])
            if not env.is_mutable(name):
                raise self.err(f"cannot assign to immutable binding '{name}'", node[1])
            self.check_expr(node[2], env, ty)
            return VOID
        if h == "if":
            if len(node) not in (3, 4):
                raise self.err("(if cond then [else])", node)
            self.check_expr(node[1], env, BOOL)
            then_env = env.child()
            if len(node) == 3:
                tty = self.check_expr(node[2], then_env, expected)
                if tty not in (VOID, NEVER):
                    raise self.err("if without else must have void branches", node)
                return VOID
            then_ty = self.check_expr(node[2], then_env, expected)
            else_env = env.child()
            else_expected = expected if expected is not None else (then_ty if then_ty != NEVER else None)
            else_ty = self.check_expr(node[3], else_env, else_expected)
            if then_ty == NEVER:
                return else_ty
            if else_ty == NEVER:
                return then_ty
            if then_ty != else_ty:
                raise self.err(f"if branches have different types: {type_name(then_ty)} and {type_name(else_ty)}", node)
            return then_ty
        if h == "cond":
            return self.check_cond(node, env, expected)
        if h == "match":
            return self.check_match(node, env, expected)
        if h == "do":
            if len(node) == 1:
                return VOID
            child = env.child()
            return self.check_body(node[1:], child, expected)
        if h == "while":
            if len(node) < 3:
                raise self.err("(while cond body...)", node)
            self.check_expr(node[1], env, BOOL)
            child = env.child()
            self.loop_depth += 1
            try:
                for e in node[2:]:
                    self.check_expr(e, child, None)
            finally:
                self.loop_depth -= 1
            return VOID
        if h in ("break", "continue"):
            if len(node) != 1:
                raise self.err(f"({h}) takes no arguments", node)
            if self.loop_depth <= 0:
                raise self.err(f"'{h}' outside loop", node)
            return VOID
        if h == "return":
            if len(node) != 2:
                raise self.err("(return expr)", node)
            expected_ret = getattr(self, "_current_fn", None).ret if getattr(self, "_current_fn", None) else None
            if expected_ret is None:
                raise self.err("return outside function", node)
            self.check_expr(node[1], env, expected_ret)
            return NEVER
        if h == "field":
            if len(node) != 3 or not isinstance(node[2], Symbol):
                raise self.err("(field struct-expr field-name)", node)
            st = self.check_expr(node[1], env, None)
            if not isinstance(st, StructType):
                raise self.err(f"field access requires a struct, got {type_name(st)}", node)
            sdef = self.prog.structs[st.name]
            for f in sdef.fields:
                if f.name == str(node[2]):
                    if expected is not None and f.ty != expected:
                        raise self.err(f"expected {type_name(expected)}, got {type_name(f.ty)}", node)
                    return f.ty
            raise self.err(f"struct '{st.name}' has no field '{node[2]}'", node)
        if h == "set-field!":
            if len(node) != 4 or not isinstance(node[2], Symbol):
                raise self.err("(set-field! struct-expr field-name value)", node)
            st = self.check_mutable_lvalue(node[1], env)
            if not isinstance(st, StructType):
                raise self.err(f"set-field! requires a struct, got {type_name(st)}", node)
            sdef = self.prog.structs[st.name]
            fld = next((f for f in sdef.fields if f.name == str(node[2])), None)
            if fld is None:
                raise self.err(f"struct '{st.name}' has no field '{node[2]}'", node)
            self.check_expr(node[3], env, fld.ty)
            return VOID
        if h == "println":
            for a in node[1:]:
                self.check_expr(a, env, None)
            return VOID
        if h == "len":
            if len(node) != 2:
                raise self.err("(len str)", node)
            self.check_expr(node[1], env, STR)
            return U64
        if h == "str-byte-len":
            if len(node) != 2:
                raise self.err("(str-byte-len str)", node)
            self.check_expr(node[1], env, STR)
            return U64
        if h == "str-concat":
            if len(node) < 2:
                raise self.err("(str-concat str...)", node)
            for a in node[1:]:
                self.check_expr(a, env, STR)
            return STR
        if h == "int->str":
            if len(node) != 2:
                raise self.err("(int->str int)", node)
            ty = self.check_expr(node[1], env, None)
            if ty not in INT_TYPES:
                raise self.err("int->str requires an integer", node)
            return STR
        if h == "float->str":
            if len(node) != 2:
                raise self.err("(float->str float)", node)
            ty = self.check_expr(node[1], env, None)
            if ty not in FLOAT_TYPES:
                raise self.err("float->str requires a float", node)
            return STR
        if h == "str-get":
            if len(node) != 3:
                raise self.err("(str-get str index)", node)
            self.check_expr(node[1], env, STR)
            self.check_expr(node[2], env, U64)
            return U8
        if h == "vec-new":
            if len(node) != 2:
                raise self.err("(vec-new T)", node)
            vt = VecType(self.parse_type(node[1]))
            if expected is not None and expected != vt:
                raise self.err(f"expected {type_name(expected)}, got {type_name(vt)}", node)
            return vt
        if h == "vec-push!":
            if len(node) != 3:
                raise self.err("(vec-push! vec value)", node)
            vt = self.check_expr(node[1], env, None)
            if not isinstance(vt, VecType):
                raise self.err(f"vec-push! requires a vector, got {type_name(vt)}", node)
            self.check_expr(node[2], env, vt.elem)
            return VOID
        if h == "vec-len":
            if len(node) != 2:
                raise self.err("(vec-len vec)", node)
            vt = self.check_expr(node[1], env, None)
            if not isinstance(vt, VecType):
                raise self.err(f"vec-len requires a vector, got {type_name(vt)}", node)
            return U64
        if h == "vec-get":
            if len(node) != 3:
                raise self.err("(vec-get vec index)", node)
            vt = self.check_expr(node[1], env, None)
            if not isinstance(vt, VecType):
                raise self.err(f"vec-get requires a vector, got {type_name(vt)}", node)
            self.check_expr(node[2], env, U64)
            if expected is not None and vt.elem != expected:
                raise self.err(f"expected {type_name(expected)}, got {type_name(vt.elem)}", node)
            return vt.elem
        if h == "vec-set!":
            if len(node) != 4:
                raise self.err("(vec-set! vec index value)", node)
            vt = self.check_expr(node[1], env, None)
            if not isinstance(vt, VecType):
                raise self.err(f"vec-set! requires a vector, got {type_name(vt)}", node)
            self.check_expr(node[2], env, U64)
            self.check_expr(node[3], env, vt.elem)
            return VOID
        if h == "bytes-new":
            if len(node) != 2:
                raise self.err("(bytes-new capacity)", node)
            self.check_expr(node[1], env, U64)
            if expected is not None and expected != BYTES:
                raise self.err(f"expected {type_name(expected)}, got bytes", node)
            return BYTES
        if h == "bytes-from-str":
            if len(node) != 2:
                raise self.err("(bytes-from-str str)", node)
            self.check_expr(node[1], env, STR)
            return BYTES
        if h == "bytes-to-str":
            if len(node) != 2:
                raise self.err("(bytes-to-str bytes)", node)
            self.check_expr(node[1], env, BYTES)
            return STR
        if h == "bytes-len":
            if len(node) != 2:
                raise self.err("(bytes-len bytes)", node)
            self.check_expr(node[1], env, BYTES)
            return U64
        if h == "bytes-get":
            if len(node) != 3:
                raise self.err("(bytes-get bytes index)", node)
            self.check_expr(node[1], env, BYTES)
            self.check_expr(node[2], env, U64)
            return U8
        if h == "bytes-set!":
            if len(node) != 4:
                raise self.err("(bytes-set! bytes index value)", node)
            self.check_expr(node[1], env, BYTES)
            self.check_expr(node[2], env, U64)
            self.check_expr(node[3], env, U8)
            return VOID
        if h == "bytes-push!":
            if len(node) != 3:
                raise self.err("(bytes-push! bytes value)", node)
            self.check_expr(node[1], env, BYTES)
            self.check_expr(node[2], env, U8)
            return VOID
        if h == "panic":
            if len(node) != 2:
                raise self.err("(panic message)", node)
            self.check_expr(node[1], env, STR)
            return NEVER
        if h == "f32-bits":
            if len(node) != 2:
                raise self.err("(f32-bits value)", node)
            self.check_expr(node[1], env, F32)
            return U32
        if h == "bits-f32":
            if len(node) != 2:
                raise self.err("(bits-f32 bits)", node)
            self.check_expr(node[1], env, U32)
            return F32
        if h == "f64-bits":
            if len(node) != 2:
                raise self.err("(f64-bits value)", node)
            self.check_expr(node[1], env, F64)
            return U64
        if h == "bits-f64":
            if len(node) != 2:
                raise self.err("(bits-f64 bits)", node)
            self.check_expr(node[1], env, U64)
            return F64

        # User-defined function or extern call?
        if h in self.prog.functions or h in self.prog.externs:
            fn = self.prog.functions.get(h) or self.prog.externs.get(h)
            if len(node) - 1 != len(fn.params):
                raise self.err(
                    f"function '{h}' expects {len(fn.params)} arguments, got {len(node) - 1}",
                    node,
                )
            mut_params = getattr(fn, "mut_params", set())
            for arg, (pname, pty) in zip(node[1:], fn.params):
                if pname in mut_params:
                    self.check_mutable_lvalue(arg, env, pty)
                else:
                    self.check_expr(arg, env, pty)
            if expected is not None and fn.ret != expected:
                raise self.err(f"expected {type_name(expected)}, got {type_name(fn.ret)}", node)
            return fn.ret

        # Struct constructor: (Point 1.0 2.0)
        if h in self.prog.structs:
            sdef = self.prog.structs[h]
            if len(node) - 1 != len(sdef.fields):
                raise self.err(
                    f"struct '{h}' expects {len(sdef.fields)} fields, got {len(node) - 1}",
                    node,
                )
            for arg, f in zip(node[1:], sdef.fields):
                self.check_expr(arg, env, f.ty)
            st = self.prog.type_names[h]
            if expected is not None and expected != st:
                raise self.err(f"expected {type_name(expected)}, got {h}", node)
            return st

        # Enum constructor: (Shape.Circle 1.0)
        if "." in h:
            ename, vname = h.rsplit(".", 1)
            if ename in self.prog.enums:
                edef = self.prog.enums[ename]
                vdef = next((v for v in edef.variants if v.name == vname), None)
                if vdef is None:
                    raise self.err(f"enum '{ename}' has no variant '{vname}'", node)
                if vdef.payload is None:
                    if len(node) != 1:
                        raise self.err(f"variant '{h}' takes no payload", node)
                else:
                    if len(node) != 2:
                        raise self.err(f"variant '{h}' expects 1 payload", node)
                    self.check_expr(node[1], env, vdef.payload)
                et = self.prog.type_names[ename]
                if expected is not None and expected != et:
                    raise self.err(f"expected {type_name(expected)}, got {ename}", node)
                return et

        raise self.err(f"unknown form or function '{h}'", node)

    def _binary_operand_types(self, lhs: Any, rhs: Any, env: TypeEnv,
                              expected: Optional[Type] = None) -> Tuple[Type, Type]:
        lhs_lit = self.is_int_literal(lhs) or self.is_float_literal(lhs)
        rhs_lit = self.is_int_literal(rhs) or self.is_float_literal(rhs)
        if lhs_lit and rhs_lit:
            lt = self.check_expr(lhs, env, expected)
            rt = self.check_expr(rhs, env, lt)
            return lt, rt
        if lhs_lit and not rhs_lit:
            rt = self.check_expr(rhs, env, expected)
            lt = self.check_expr(lhs, env, rt if (rt in NUMERIC_TYPES) else None)
            return lt, rt
        if rhs_lit and not lhs_lit:
            lt = self.check_expr(lhs, env, expected)
            rt = self.check_expr(rhs, env, lt if (lt in NUMERIC_TYPES) else None)
            return lt, rt
        lt = self.check_expr(lhs, env, expected)
        rt = self.check_expr(rhs, env, lt if (lt in NUMERIC_TYPES) else None)
        return lt, rt

    def check_arith(self, op: str, node: Any, env: TypeEnv, expected: Optional[Type]) -> Type:
        args = node[1:]
        if op in ("+", "*"):
            if len(args) < 2:
                raise self.err(f"'{op}' expects at least 2 arguments", node)
        elif op == "-":
            if len(args) not in (1, 2):
                raise self.err("'-' expects 1 or 2 arguments", node)
        else:
            if len(args) != 2:
                raise self.err(f"'{op}' expects 2 arguments", node)

        if len(args) == 1:
            ty = self.check_expr(args[0], env, expected if expected in NUMERIC_TYPES else None)
            if ty not in NUMERIC_TYPES:
                raise self.err(f"'{op}' requires numeric operand, got {type_name(ty)}", node)
            return ty

        # Pick the first non-literal operand as the common type so that a
        # leading literal adopts the typed operand's type (e.g. (+ 1 x)).
        first_nonlit = None
        for a in args:
            if not (self.is_int_literal(a) or self.is_float_literal(a)):
                first_nonlit = a
                break
        if first_nonlit is not None:
            base = self.check_expr(first_nonlit, env, expected if expected in NUMERIC_TYPES else None)
            if base not in NUMERIC_TYPES:
                raise self.err(f"'{op}' requires numeric operands, got {type_name(base)}", node)
            for a in args:
                if a is first_nonlit:
                    continue
                ty = self.check_expr(a, env, base)
                if ty != base:
                    raise self.err(
                        f"'{op}' operands must have the same type: {type_name(base)} vs {type_name(ty)}",
                        node,
                    )
            return base
        base = self.check_expr(args[0], env, expected if expected in NUMERIC_TYPES else None)
        if base not in NUMERIC_TYPES:
            raise self.err(f"'{op}' requires numeric operands, got {type_name(base)}", node)
        for a in args[1:]:
            ty = self.check_expr(a, env, base)
            if ty != base:
                raise self.err(
                    f"'{op}' operands must have the same type: {type_name(base)} vs {type_name(ty)}",
                    node,
                )
        return base

    def check_compare(self, op: str, node: Any, env: TypeEnv) -> Type:
        if len(node) != 3:
            raise self.err(f"'{op}' expects 2 arguments", node)
        lt, rt = self._binary_operand_types(node[1], node[2], env)
        if lt != rt or lt not in NUMERIC_TYPES:
            raise self.err(f"'{op}' requires matching numeric operands, got {type_name(lt)} and {type_name(rt)}", node)
        return BOOL

    def check_equality(self, op: str, node: Any, env: TypeEnv) -> Type:
        if len(node) != 3:
            raise self.err(f"'{op}' expects 2 arguments", node)
        lt, rt = self._binary_operand_types(node[1], node[2], env)
        if lt != rt:
            raise self.err(f"'{op}' requires matching operand types, got {type_name(lt)} and {type_name(rt)}", node)
        if lt in NUMERIC_TYPES or lt in (BOOL, STR, CAP) or isinstance(lt, (StructType, EnumType)):
            return BOOL
        raise self.err(f"'{op}' is not supported for {type_name(lt)}", node)

    def check_let(self, node: Any, env: TypeEnv, expected: Optional[Type]) -> Type:
        if len(node) < 3 or not isinstance(node[1], SVector):
            raise self.err("(let [name expr ...] body...)", node)
        bindings = node[1]
        if len(bindings) % 2 != 0:
            raise self.err("let bindings must be [name expr ...] pairs", bindings)
        child = env.child()
        for i in range(0, len(bindings), 2):
            bname_node = bindings[i]
            if not isinstance(bname_node, Symbol):
                raise self.err("let binding name must be a symbol", bname_node)
            bty = self.check_expr(bindings[i + 1], child, None)
            child.define(str(bname_node), bty, False)
        return self.check_body(node[2:], child, expected)

    def check_var(self, node: Any, env: TypeEnv) -> Type:
        if len(node) != 4 or not isinstance(node[1], Symbol):
            raise self.err("(var name type expr)", node)
        ty = self.parse_type(node[2])
        self.check_expr(node[3], env, ty)
        env.define(str(node[1]), ty, True)
        return VOID

    def check_cond(self, node: Any, env: TypeEnv, expected: Optional[Type]) -> Type:
        if len(node) < 2:
            raise self.err("(cond (test expr) ... (else expr))", node)
        result_ty: Optional[Type] = expected
        has_else = False
        for clause in node[1:]:
            if not isinstance(clause, SList) or len(clause) != 2:
                raise self.err("cond clause must be (test expr)", clause)
            test = clause[0]
            branch_env = env.child()
            if isinstance(test, Symbol) and test == "else":
                has_else = True
                ty = self.check_expr(clause[1], branch_env, result_ty)
                if ty == NEVER:
                    continue
                if result_ty is None:
                    result_ty = ty
                elif ty != result_ty:
                    raise self.err(f"cond branches have different types: {type_name(result_ty)} and {type_name(ty)}", clause)
                continue
            self.check_expr(test, env, BOOL)
            ty = self.check_expr(clause[1], branch_env, result_ty)
            if ty == NEVER:
                continue
            if result_ty is None:
                result_ty = ty
            elif ty != result_ty:
                raise self.err(f"cond branches have different types: {type_name(result_ty)} and {type_name(ty)}", clause)
        if not has_else:
            raise self.err("cond requires an (else expr) clause in v0", node)
        if result_ty is None:
            return NEVER
        return result_ty

    def check_match(self, node: Any, env: TypeEnv, expected: Optional[Type]) -> Type:
        if len(node) < 3:
            raise self.err("(match expr (pattern body...) ...)", node)
        scrut_ty = self.check_expr(node[1], env, None)
        result_ty: Optional[Type] = expected
        for clause in node[2:]:
            if not isinstance(clause, SList) or len(clause) < 2:
                raise self.err("match clause must be (pattern body...)", clause)
            pat = clause[0]
            child = env.child()
            self.check_pattern(pat, scrut_ty, child)
            ty = self.check_body(clause[1:], child, result_ty)
            if ty == NEVER:
                continue
            if result_ty is None:
                result_ty = ty
            elif ty != result_ty:
                raise self.err(f"match branches have different types: {type_name(result_ty)} and {type_name(ty)}", clause)
        if result_ty is None:
            return NEVER
        return result_ty

    def check_pattern(self, pat: Any, scrut_ty: Type, env: TypeEnv) -> None:
        if isinstance(pat, Symbol):
            if pat == "_":
                return
            # Pattern bindings may shadow outer locals; duplicates within the
            # same pattern are still rejected.
            if str(pat) in env.vars:
                raise self.err(f"duplicate pattern binding '{pat}'", pat)
            env.define(str(pat), scrut_ty, False)
            return
        if isinstance(pat, bool):
            if scrut_ty != BOOL:
                raise self.err(f"bool pattern for {type_name(scrut_ty)}", pat)
            return
        if isinstance(pat, int) and not isinstance(pat, bool):
            if scrut_ty not in INT_TYPES:
                raise self.err(f"integer pattern for {type_name(scrut_ty)}", pat)
            bits = int_bits(scrut_ty)
            if scrut_ty in SIGNED_INT_TYPES:
                lo, hi = -(1 << (bits - 1)), (1 << (bits - 1)) - 1
            else:
                lo, hi = 0, (1 << bits) - 1
            if pat < lo or pat > hi:
                raise self.err(f"integer pattern {pat} out of range for {type_name(scrut_ty)}", pat)
            self.prog.node_types[id(pat)] = scrut_ty
            return
        if isinstance(pat, float):
            if scrut_ty not in FLOAT_TYPES:
                raise self.err(f"float pattern for {type_name(scrut_ty)}", pat)
            self.prog.node_types[id(pat)] = scrut_ty
            return
        if isinstance(pat, str) and not isinstance(pat, Symbol):
            if scrut_ty != STR:
                raise self.err(f"string pattern for {type_name(scrut_ty)}", pat)
            return
        if isinstance(pat, SList) and pat and isinstance(pat[0], Symbol):
            if not isinstance(scrut_ty, EnumType):
                raise self.err(f"enum variant pattern for {type_name(scrut_ty)}", pat)
            edef = self.prog.enums[scrut_ty.name]
            vname = str(pat[0])
            vdef = next((v for v in edef.variants if v.name == vname), None)
            if vdef is None:
                raise self.err(f"enum '{scrut_ty.name}' has no variant '{vname}'", pat)
            if vdef.payload is None:
                if len(pat) != 1:
                    raise self.err(f"variant '{vname}' has no payload", pat)
            else:
                if len(pat) != 2:
                    raise self.err(f"variant '{vname}' expects 1 pattern", pat)
                self.check_pattern(pat[1], vdef.payload, env)
            return
        raise self.err("unsupported match pattern", pat)


# ---------------------------------------------------------------------------
# Runtime values / evaluator
# ---------------------------------------------------------------------------


@dataclass
class StructValue:
    ty: StructType
    fields: Dict[str, Any]


@dataclass
class EnumValue:
    ty: EnumType
    variant: str
    payload: Any = None


@dataclass
class VecValue:
    ty: VecType
    items: List[Any]


class _ReturnSignal(Exception):
    def __init__(self, value: Any):
        self.value = value


class _BreakSignal(Exception):
    pass


class _ContinueSignal(Exception):
    pass


def copy_value(v: Any) -> Any:
    """Copy value-type structs/enums; bytes and vec are mutable reference types."""
    if isinstance(v, StructValue):
        return StructValue(v.ty, {k: copy_value(x) for k, x in v.fields.items()})
    if isinstance(v, EnumValue):
        return EnumValue(v.ty, v.variant, copy_value(v.payload))
    return v


class ValueRef:
    def __init__(self, mutable: bool = True):
        self.mutable = mutable

    def get(self) -> Any:
        raise NotImplementedError

    def set(self, value: Any) -> None:
        raise NotImplementedError


class SlotRef(ValueRef):
    def __init__(self, value: Any, mutable: bool = True):
        super().__init__(mutable)
        self.value = value

    def get(self) -> Any:
        return self.value

    def set(self, value: Any) -> None:
        self.value = value


class FieldRef(ValueRef):
    def __init__(self, parent: ValueRef, field: str):
        super().__init__(parent.mutable)
        self.parent = parent
        self.field = field

    def get(self) -> Any:
        st = self.parent.get()
        if not isinstance(st, StructValue):
            raise RuntimeError_("field access requires a struct")
        return st.fields[self.field]

    def set(self, value: Any) -> None:
        st = self.parent.get()
        if not isinstance(st, StructValue):
            raise RuntimeError_("field access requires a struct")
        st.fields[self.field] = value


class RuntimeEnv:
    def __init__(self, parent: Optional["RuntimeEnv"] = None):
        self.parent = parent
        self.vars: Dict[str, ValueRef] = {}

    def define(self, name: str, value: Any, mutable: bool = False) -> None:
        self.vars[name] = SlotRef(value, mutable)

    def define_ref(self, name: str, ref: ValueRef) -> None:
        self.vars[name] = ref

    def lookup_ref(self, name: str) -> ValueRef:
        env: Optional[RuntimeEnv] = self
        while env is not None:
            if name in env.vars:
                return env.vars[name]
            env = env.parent
        raise RuntimeError_(f"unknown variable '{name}'")

    def get(self, name: str) -> Any:
        return copy_value(self.lookup_ref(name).get())

    def set(self, name: str, value: Any) -> None:
        ref = self.lookup_ref(name)
        if not ref.mutable:
            raise RuntimeError_(f"cannot assign to immutable binding '{name}'")
        ref.set(copy_value(value))

    def child(self) -> "RuntimeEnv":
        return RuntimeEnv(self)


def format_value(v: Any) -> str:
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, float):
        return repr(v)
    if isinstance(v, str):
        return v
    if isinstance(v, StructValue):
        parts = ", ".join(f"{k}: {format_value(x)}" for k, x in v.fields.items())
        return f"{v.ty.name}({parts})"
    if isinstance(v, EnumValue):
        if v.payload is None:
            return f"{v.ty.name}.{v.variant}"
        return f"{v.ty.name}.{v.variant}({format_value(v.payload)})"
    if isinstance(v, VecValue):
        return "[" + ", ".join(format_value(x) for x in v.items) + "]"
    if isinstance(v, (bytes, bytearray)):
        return "bytes(" + " ".join(f"{b:02x}" for b in v) + ")"
    if v is None:
        return "void"
    return str(v)


class Interpreter:
    def __init__(self, prog: CheckedProgram,
                 host_functions: Optional[Dict[str, Any]] = None):
        self.prog = prog
        self.host_functions = host_functions or {}

    def call(self, name: str, args: Sequence[Any] = ()) -> Any:
        if name in self.prog.functions:
            return self.call_fn(self.prog.functions[name], list(args))
        if name in self.prog.externs:
            return self.call_extern(self.prog.externs[name], list(args))
        raise RuntimeError_(f"unknown function '{name}'")

    def call_extern(self, fn: ExternDef, args: List[Any]) -> Any:
        if len(args) != len(fn.params):
            raise RuntimeError_(f"extern '{fn.name}' expects {len(fn.params)} args, got {len(args)}")
        cb = self.host_functions.get(fn.name)
        if cb is None:
            raise RuntimeError_(f"no host function bound for extern '{fn.name}'")
        try:
            return copy_value(cb(*[copy_value(a) for a in args]))
        except RuntimeError_:
            raise
        except Exception as e:
            raise RuntimeError_(f"host function '{fn.name}' failed: {e}")

    def call_fn(self, fn: FnDef, args: List[Any],
                refs: Optional[Dict[int, ValueRef]] = None) -> Any:
        if len(args) != len(fn.params):
            raise RuntimeError_(f"function '{fn.name}' expects {len(fn.params)} args, got {len(args)}")
        env = RuntimeEnv()
        for idx, ((pname, _), val) in enumerate(zip(fn.params, args)):
            if pname in fn.mut_params:
                ref = refs.get(idx) if refs is not None else None
                if ref is None:
                    ref = SlotRef(copy_value(val), True)
                if not ref.mutable:
                    raise RuntimeError_(f"mutable parameter '{pname}' requires a mutable argument")
                env.define_ref(pname, ref)
            else:
                env.define(pname, copy_value(val), False)
        try:
            result: Any = None
            for e in fn.body:
                result = self.eval(e, env)
            return copy_value(result)
        except _ReturnSignal as r:
            return copy_value(r.value)

    def resolve_lvalue(self, node: Any, env: RuntimeEnv) -> ValueRef:
        if isinstance(node, Symbol):
            ref = env.lookup_ref(str(node))
            if not ref.mutable:
                raise RuntimeError_(f"cannot mutate immutable binding '{node}'")
            return ref
        if (isinstance(node, SList) and len(node) == 3 and
                isinstance(node[0], Symbol) and node[0] == "field" and
                isinstance(node[2], Symbol)):
            parent = self.resolve_lvalue(node[1], env)
            parent_val = parent.get()
            if not isinstance(parent_val, StructValue):
                raise RuntimeError_("field access requires a struct")
            fname = str(node[2])
            if fname not in parent_val.fields:
                raise RuntimeError_(f"struct '{parent_val.ty.name}' has no field '{fname}'")
            return FieldRef(parent, fname)
        raise RuntimeError_("mutable target must be a mutable variable or a field path rooted at one")

    def _node_type(self, node: Any) -> Optional[Type]:
        return self.prog.node_types.get(id(node))

    def eval(self, node: Any, env: RuntimeEnv) -> Any:
        if isinstance(node, bool):
            return node
        if isinstance(node, int):
            ty = self._node_type(node)
            return wrap_int(node, ty) if ty in INT_TYPES else node
        if isinstance(node, float):
            ty = self._node_type(node)
            return wrap_float(node, ty) if ty in FLOAT_TYPES else node
        if isinstance(node, str) and not isinstance(node, Symbol):
            return node
        if isinstance(node, Symbol):
            return env.get(str(node))
        if not isinstance(node, SList) or not node:
            raise RuntimeError_("invalid expression")
        head = node[0]
        if not isinstance(head, Symbol):
            raise RuntimeError_("expression head must be a symbol")
        h = str(head)

        if h in ("+", "-", "*", "/", "%"):
            return self.eval_arith(h, node, env)
        if h in ("<", "<=", ">", ">=", "==", "!="):
            a = self.eval(node[1], env)
            b = self.eval(node[2], env)
            if h == "<":
                return a < b
            if h == "<=":
                return a <= b
            if h == ">":
                return a > b
            if h == ">=":
                return a >= b
            if h == "==":
                return a == b
            return a != b
        if h == "&&":
            a = self.eval(node[1], env)
            if not a:
                return False
            return bool(self.eval(node[2], env))
        if h == "||":
            a = self.eval(node[1], env)
            if a:
                return True
            return bool(self.eval(node[2], env))
        if h == "!":
            return not bool(self.eval(node[1], env))
        if h in ("&", "|", "^", "<<", ">>"):
            a = self.eval(node[1], env)
            b = self.eval(node[2], env)
            if h == "&":
                out = a & b
            elif h == "|":
                out = a | b
            elif h == "^":
                out = a ^ b
            elif h == "<<":
                out = a << b
            else:
                out = a >> b
            return self._wrap_value(out, self._node_type(node))
        if h == "as":
            val = self.eval(node[1], env)
            target = self._resolve_runtime_type(node[2])
            return self.cast(val, target)
        if h == "let":
            bindings = node[1]
            child = env.child()
            for i in range(0, len(bindings), 2):
                name = str(bindings[i])
                child.define(name, copy_value(self.eval(bindings[i + 1], child)), False)
            result: Any = None
            for e in node[2:]:
                result = self.eval(e, child)
            return copy_value(result)
        if h == "var":
            name = str(node[1])
            val = self.eval(node[3], env)
            env.define(name, copy_value(val), True)
            return None
        if h == "set!":
            val = self.eval(node[2], env)
            env.set(str(node[1]), val)
            return None
        if h == "if":
            cond = self.eval(node[1], env)
            if cond:
                return self.eval(node[2], env.child())
            if len(node) == 4:
                return self.eval(node[3], env.child())
            return None
        if h == "cond":
            for clause in node[1:]:
                test = clause[0]
                if isinstance(test, Symbol) and test == "else":
                    return self.eval(clause[1], env.child())
                if self.eval(test, env):
                    return self.eval(clause[1], env.child())
            return None
        if h == "match":
            val = self.eval(node[1], env)
            for clause in node[2:]:
                pat = clause[0]
                binds: Dict[str, Any] = {}
                if self.match_pattern(pat, val, binds):
                    child = env.child()
                    for k, v in binds.items():
                        child.define(k, copy_value(v), False)
                    result = None
                    for e in clause[1:]:
                        result = self.eval(e, child)
                    return copy_value(result)
            raise RuntimeError_("no match clause matched")
        if h == "do":
            child = env.child()
            result = None
            for e in node[1:]:
                result = self.eval(e, child)
            return copy_value(result)
        if h == "while":
            while self.eval(node[1], env):
                child = env.child()
                try:
                    for e in node[2:]:
                        self.eval(e, child)
                except _ContinueSignal:
                    continue
                except _BreakSignal:
                    break
            return None
        if h == "break":
            raise _BreakSignal()
        if h == "continue":
            raise _ContinueSignal()
        if h == "return":
            raise _ReturnSignal(self.eval(node[1], env))
        if h == "field":
            st = self.eval(node[1], env)
            if not isinstance(st, StructValue):
                raise RuntimeError_("field access requires a struct")
            return copy_value(st.fields[str(node[2])])
        if h == "set-field!":
            target = self.resolve_lvalue(node[1], env)
            st = target.get()
            if not isinstance(st, StructValue):
                raise RuntimeError_("set-field! requires a struct")
            fname = str(node[2])
            if fname not in st.fields:
                raise RuntimeError_(f"struct '{st.ty.name}' has no field '{fname}'")
            st.fields[fname] = copy_value(self.eval(node[3], env))
            return None
        if h == "println":
            print(" ".join(format_value(self.eval(a, env)) for a in node[1:]))
            return None
        if h == "len":
            s = self.eval(node[1], env)
            return len(s)
        if h == "str-byte-len":
            s = self.eval(node[1], env)
            if not isinstance(s, str) or isinstance(s, Symbol):
                raise RuntimeError_("str-byte-len requires a string")
            return len(s.encode("utf-8"))
        if h == "str-concat":
            return "".join(str(self.eval(a, env)) for a in node[1:])
        if h == "int->str":
            return str(self.eval(node[1], env))
        if h == "float->str":
            return str(self.eval(node[1], env))
        if h == "str-get":
            s = self.eval(node[1], env)
            idx = self.eval(node[2], env)
            if idx < 0 or idx >= len(s):
                raise RuntimeError_("str-get index out of range")
            return ord(s[idx]) & 0xFF
        if h == "vec-new":
            return VecValue(self._resolve_runtime_type(node[1]), [])
        if h == "vec-push!":
            v = self.eval(node[1], env)
            if not isinstance(v, VecValue):
                raise RuntimeError_("vec-push! requires a vector")
            v.items.append(copy_value(self.eval(node[2], env)))
            return None
        if h == "vec-len":
            v = self.eval(node[1], env)
            if not isinstance(v, VecValue):
                raise RuntimeError_("vec-len requires a vector")
            return len(v.items)
        if h == "vec-get":
            v = self.eval(node[1], env)
            if not isinstance(v, VecValue):
                raise RuntimeError_("vec-get requires a vector")
            idx = self.eval(node[2], env)
            if idx < 0 or idx >= len(v.items):
                raise RuntimeError_("vec-get index out of range")
            return copy_value(v.items[idx])
        if h == "vec-set!":
            v = self.eval(node[1], env)
            if not isinstance(v, VecValue):
                raise RuntimeError_("vec-set! requires a vector")
            idx = self.eval(node[2], env)
            if idx < 0 or idx >= len(v.items):
                raise RuntimeError_("vec-set! index out of range")
            v.items[idx] = copy_value(self.eval(node[3], env))
            return None
        if h == "bytes-new":
            cap = self.eval(node[1], env)
            if cap < 0:
                raise RuntimeError_("bytes-new negative capacity")
            return bytearray()
        if h == "bytes-from-str":
            return bytearray(str(self.eval(node[1], env)).encode("utf-8"))
        if h == "bytes-to-str":
            b = self.eval(node[1], env)
            if not isinstance(b, (bytes, bytearray)):
                raise RuntimeError_("bytes-to-str requires bytes")
            try:
                return bytes(b).decode("utf-8")
            except UnicodeDecodeError:
                raise RuntimeError_("bytes-to-str: invalid UTF-8")
        if h == "bytes-len":
            b = self.eval(node[1], env)
            if not isinstance(b, (bytes, bytearray)):
                raise RuntimeError_("bytes-len requires bytes")
            return len(b)
        if h == "bytes-get":
            b = self.eval(node[1], env)
            if not isinstance(b, (bytes, bytearray)):
                raise RuntimeError_("bytes-get requires bytes")
            idx = self.eval(node[2], env)
            if idx < 0 or idx >= len(b):
                raise RuntimeError_("bytes-get index out of range")
            return b[idx]
        if h == "bytes-set!":
            b = self.eval(node[1], env)
            if not isinstance(b, (bytes, bytearray)):
                raise RuntimeError_("bytes-set! requires bytes")
            idx = self.eval(node[2], env)
            if idx < 0 or idx >= len(b):
                raise RuntimeError_("bytes-set! index out of range")
            val = self.eval(node[3], env)
            if val < 0 or val > 255:
                raise RuntimeError_("bytes-set! value out of range")
            b[idx] = val
            return None
        if h == "bytes-push!":
            b = self.eval(node[1], env)
            if not isinstance(b, (bytes, bytearray)):
                raise RuntimeError_("bytes-push! requires bytes")
            val = self.eval(node[2], env)
            if val < 0 or val > 255:
                raise RuntimeError_("bytes-push! value out of range")
            b.append(val)
            return None
        if h == "panic":
            raise RuntimeError_(str(self.eval(node[1], env)))
        if h == "f32-bits":
            v = self.eval(node[1], env)
            if isinstance(v, F32Value):
                return v.bits
            v = wrap_float(float(v), F32)
            return v.bits
        if h == "bits-f32":
            bits = int(self.eval(node[1], env)) & 0xFFFFFFFF
            return f32_from_bits(bits)
        if h == "f64-bits":
            v = float(self.eval(node[1], env))
            return struct.unpack("<Q", struct.pack("<d", v))[0]
        if h == "bits-f64":
            bits = int(self.eval(node[1], env)) & 0xFFFFFFFFFFFFFFFF
            return struct.unpack("<d", struct.pack("<Q", bits))[0]
        if h in self.prog.functions:
            fn = self.prog.functions[h]
            args: List[Any] = []
            refs: Dict[int, ValueRef] = {}
            for idx, (arg_node, (pname, _)) in enumerate(zip(node[1:], fn.params)):
                if pname in fn.mut_params:
                    ref = self.resolve_lvalue(arg_node, env)
                    refs[idx] = ref
                    args.append(ref.get())
                else:
                    args.append(self.eval(arg_node, env))
            return self.call_fn(fn, args, refs)
        if h in self.prog.externs:
            fn = self.prog.externs[h]
            args = [self.eval(a, env) for a in node[1:]]
            return self.call_extern(fn, args)
        if h in self.prog.structs:
            sdef = self.prog.structs[h]
            vals = [copy_value(self.eval(a, env)) for a in node[1:]]
            return StructValue(self.prog.type_names[h], {f.name: v for f, v in zip(sdef.fields, vals)})
        if "." in h:
            ename, vname = h.rsplit(".", 1)
            if ename in self.prog.enums:
                val = copy_value(self.eval(node[1], env)) if len(node) == 2 else None
                return EnumValue(self.prog.type_names[ename], vname, val)
        raise RuntimeError_(f"unknown function or form '{h}'")

    def _resolve_runtime_type(self, node: Any) -> Type:
        if isinstance(node, Symbol):
            if node in PRIM_TYPES:
                return PRIM_TYPES[node]
            if node in self.prog.type_names:
                return self.prog.type_names[node]
        if isinstance(node, SList) and node and isinstance(node[0], Symbol):
            if node[0] == "vec" and len(node) == 2:
                return VecType(self._resolve_runtime_type(node[1]))
        raise RuntimeError_("invalid type expression")

    def eval_arith(self, op: str, node: Any, env: RuntimeEnv) -> Any:
        ty = self._node_type(node)
        if len(node) == 2:
            v = self.eval(node[1], env)
            out = -v if op == "-" else v
            return self._wrap_value(out, ty)
        vals = [self.eval(a, env) for a in node[1:]]
        if op == "+":
            out = vals[0]
            for v in vals[1:]:
                out = self._wrap_value(out + v, ty)
        elif op == "*":
            out = vals[0]
            for v in vals[1:]:
                out = self._wrap_value(out * v, ty)
        elif op == "-":
            out = vals[0] - vals[1]
        elif op == "/":
            a, b = vals
            if b == 0:
                raise RuntimeError_("division by zero")
            if isinstance(a, float) or isinstance(b, float):
                out = a / b
            else:
                # C/Rust-like truncation toward zero.
                out = abs(a) // abs(b)
                if (a < 0) != (b < 0):
                    out = -out
        elif op == "%":
            a, b = vals
            if b == 0:
                raise RuntimeError_("modulo by zero")
            if isinstance(a, float) or isinstance(b, float):
                out = math.fmod(a, b)
            else:
                q = abs(a) // abs(b)
                if (a < 0) != (b < 0):
                    q = -q
                out = a - q * b
        else:
            raise RuntimeError_(f"unknown arithmetic op '{op}'")
        return self._wrap_value(out, ty)

    def _wrap_value(self, v: Any, ty: Optional[Type]) -> Any:
        if ty is None:
            return v
        if ty in INT_TYPES:
            return wrap_int(int(v), ty)
        if ty in FLOAT_TYPES:
            return wrap_float(float(v), ty)
        return v

    def cast(self, val: Any, target: Type) -> Any:
        if target == CAP:
            return wrap_int(int(val), U64)
        if target in INT_TYPES:
            if isinstance(val, float):
                if math.isnan(val) or math.isinf(val):
                    raise RuntimeError_("cannot cast non-finite float to integer")
                val = math.trunc(val)
            return wrap_int(int(val), target)
        if target in FLOAT_TYPES:
            if target == F32 and isinstance(val, F32Value):
                return val
            return wrap_float(float(val), target)
        return val

    def match_pattern(self, pat: Any, val: Any, binds: Dict[str, Any]) -> bool:
        if isinstance(pat, Symbol):
            if pat == "_":
                return True
            binds[str(pat)] = val
            return True
        if isinstance(pat, bool):
            return isinstance(val, bool) and val == pat
        if isinstance(pat, (int, float)) and not isinstance(pat, bool):
            if isinstance(pat, int):
                return isinstance(val, int) and not isinstance(val, bool) and val == pat
            pty = self.prog.node_types.get(id(pat))
            if pty in FLOAT_TYPES:
                pat = wrap_float(pat, pty)
            return isinstance(val, float) and val == pat
        if isinstance(pat, str) and not isinstance(pat, Symbol):
            return isinstance(val, str) and not isinstance(val, Symbol) and val == pat
        if isinstance(pat, SList) and pat and isinstance(pat[0], Symbol):
            if not isinstance(val, EnumValue):
                return False
            if val.variant != str(pat[0]):
                return False
            if len(pat) == 1:
                return val.payload is None
            if len(pat) == 2:
                return self.match_pattern(pat[1], val.payload, binds)
        return False


# ---------------------------------------------------------------------------
# Public API / CLI
# ---------------------------------------------------------------------------


class Program:
    def __init__(self, source: str, filename: str = "<input>",
                 host_functions: Optional[Dict[str, Any]] = None):
        self.filename = filename
        self.forms = Parser(source, filename).parse_all()
        self.checked = TypeChecker(self.forms).check()
        self.interp = Interpreter(self.checked, host_functions)

    def call(self, name: str, args: Sequence[Any] = ()) -> Any:
        return self.interp.call(name, args)

    @property
    def module(self) -> Optional[str]:
        return self.checked.module

    @property
    def functions(self):
        return self.checked.functions

    @property
    def interfaces(self):
        return self.checked.interfaces

    @property
    def reflect_enabled(self) -> bool:
        return self.checked.reflect_enabled

    def describe(self) -> Dict[str, Any]:
        from descriptors import describe_program
        return describe_program(self.checked)

    def descriptor_bytes(self) -> Optional[bytes]:
        if not self.checked.reflect_enabled:
            return None
        from descriptors import encode_descriptors
        return encode_descriptors(self.checked)


def main(argv: List[str]) -> int:
    if len(argv) < 2:
        print("usage: interpreter.py <file.cardl> [--check] [--describe] [--descriptor-out PATH]",
              file=sys.stderr)
        return 2
    path = argv[1]
    args = argv[2:]
    check_only = "--check" in args
    describe = "--describe" in args
    desc_out = None
    if "--descriptor-out" in args:
        i = args.index("--descriptor-out") + 1
        if i >= len(args):
            print("missing path after --descriptor-out", file=sys.stderr)
            return 2
        desc_out = args[i]
    try:
        with open(path, "r", encoding="utf-8") as f:
            src = f.read()
        prog = Program(src, path)
        if describe:
            import json
            print(json.dumps(prog.describe(), indent=2, sort_keys=True))
        if desc_out is not None:
            data = prog.descriptor_bytes()
            if data is None:
                print("error: module does not enable (reflect)", file=sys.stderr)
                return 1
            with open(desc_out, "wb") as f:
                f.write(data)
        if not check_only and not describe and desc_out is None and "main" in prog.functions:
            fn = prog.functions["main"]
            if fn.params:
                print("main takes arguments; use --check or import as a module", file=sys.stderr)
                return 2
            result = prog.call("main", [])
            if fn.ret != VOID:
                print(format_value(result))
        return 0
    except CardinalError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
