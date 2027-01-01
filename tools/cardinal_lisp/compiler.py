#!/usr/bin/env python3
"""Cardinal Lisp v0 compiler spike: typed AST -> x86-64 assembly text.

This is an early stage-1 backend experiment. It compiles the integer/bool core
(functions, calls, recursion, let/var/set!, if/cond/while/break/continue/return,
integer arithmetic/comparisons/bitwise/casts) to AT&T-syntax x86-64 assembly.
It intentionally rejects floats, structs/enums/match, strings, collections,
and builtins for now; those are later backend milestones.

The emitted assembly uses a simple SysV-compatible register convention (first
six integer arguments in rdi/rsi/rdx/rcx/r8/r9, result in rax) so it can be
assembled with a cross assembler for structural tests. The final Cardinal ABI
and direct ELF/CELF writer will replace this host-assembly spike.

Usage:
    python3 tools/cardinal_lisp/compiler.py file.cardl -o out.s
"""

from __future__ import annotations

import re
import struct
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parent))
from interpreter import (  # noqa: E402
    Program,
    Symbol,
    SList,
    SVector,
    Type,
    FnDef,
    ExternDef,
    INT_TYPES,
    BOOL,
    VOID,
    FLOAT_TYPES,
    F32,
    F64,
    StructType,
    EnumType,
    VecType,
    PrimType,
    int_bits,
    SIGNED_INT_TYPES,
    UNSIGNED_INT_TYPES,
    NEVER,
    CAP,
    type_name,
    CardinalError,
)


class CompileError(CardinalError):
    pass


ARG_REGS = ["%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"]
FLOAT_ARG_REGS = ["%xmm0", "%xmm1", "%xmm2", "%xmm3", "%xmm4", "%xmm5", "%xmm6", "%xmm7"]


def align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


class Compiler:
    def __init__(self, program: Program):
        self.prog = program
        self.checked = program.checked
        self.lines: List[str] = []
        self.label_counter = 0
        self.fn: Optional[FnDef] = None
        self.slots = 0
        self.scopes: List[Dict[str, Tuple[int, Type]]] = []
        self.loop_stack: List[Tuple[str, str]] = []
        self.return_label = ""

    def err(self, msg: str, node: Any = None) -> CompileError:
        line = getattr(node, "line", 0)
        col = getattr(node, "col", 0)
        return CompileError(msg, line, col)

    def asm_name(self, name: str) -> str:
        out = re.sub(r"[^A-Za-z0-9_]", "_", name)
        if not out or out[0].isdigit():
            out = "_" + out
        return out

    def label(self, prefix: str = "L") -> str:
        self.label_counter += 1
        return f".L{prefix}_{self.label_counter}"

    def emit(self, line: str = "") -> None:
        self.lines.append(line)

    def emit_label(self, label: str) -> None:
        self.emit(f"{label}:")

    def node_type(self, node: Any) -> Type:
        ty = self.checked.node_types.get(id(node))
        if ty is None:
            raise self.err("missing type information for expression", node)
        return ty

    def is_supported_scalar(self, ty: Type) -> bool:
        return ty in INT_TYPES or ty in FLOAT_TYPES or ty in (BOOL, CAP, VOID, NEVER)

    def require_scalar(self, ty: Type, node: Any, what: str = "expression") -> None:
        if not self.is_supported_scalar(ty):
            raise self.err(f"compiler spike does not yet support {what} of type {type_name(ty)}", node)

    def is_float(self, ty: Type) -> bool:
        return ty in FLOAT_TYPES

    def float_suffix(self, ty: Type) -> str:
        return "ss" if ty == F32 else "sd"

    def emit_load_slot(self, slot: int, ty: Type) -> None:
        if ty == F32:
            self.emit(f"  movss -{slot}(%rbp), %xmm0")
        elif ty == F64:
            self.emit(f"  movsd -{slot}(%rbp), %xmm0")
        else:
            self.emit(f"  movq -{slot}(%rbp), %rax")

    def emit_store_slot(self, slot: int, ty: Type) -> None:
        if ty == F32:
            self.emit(f"  movss %xmm0, -{slot}(%rbp)")
        elif ty == F64:
            self.emit(f"  movsd %xmm0, -{slot}(%rbp)")
        else:
            self.emit(f"  movq %rax, -{slot}(%rbp)")

    def emit_push_value(self, ty: Type) -> None:
        if self.is_float(ty):
            self.emit("  movq %xmm0, %rax")
        self.emit("  pushq %rax")

    def emit_pop_bits_to_rax(self) -> None:
        self.emit("  popq %rax")

    def emit_float_literal(self, value: float, ty: Type) -> None:
        if ty == F32:
            try:
                bits = struct.unpack("<I", struct.pack("<f", value))[0]
            except OverflowError:
                bits = 0xFF800000 if value < 0 else 0x7F800000
            self.emit(f"  movl ${bits}, %eax")
            self.emit("  movd %eax, %xmm0")
        else:
            try:
                bits = struct.unpack("<Q", struct.pack("<d", value))[0]
            except OverflowError:
                bits = 0xFFF0000000000000 if value < 0 else 0x7FF0000000000000
            if bits <= 0x7FFFFFFF:
                self.emit(f"  movl ${bits}, %eax")
            else:
                self.emit(f"  movabsq ${bits}, %rax")
            self.emit("  movq %rax, %xmm0")

    def compile(self) -> str:
        self.emit(".text")
        # Emit functions in source order.
        for name, fn in self.checked.functions.items():
            self.compile_function(fn)
        # Declare externs for the assembler (no code emitted here).
        for name in self.checked.externs:
            self.emit(f".extern {self.asm_name(name)}")
        # Optional runtime type/interface descriptor blob (opt-in via (reflect)).
        if self.checked.reflect_enabled:
            from descriptors import encode_descriptors, DescriptorError
            try:
                data = encode_descriptors(self.checked)
            except DescriptorError as e:
                raise self.err(str(e))
            self.emit("")
            self.emit('.section .cardinal_types,"a",@progbits')
            self.emit(".globl cardinal_types")
            self.emit("cardinal_types:")
            for i in range(0, len(data), 16):
                chunk = data[i:i + 16]
                self.emit("  .byte " + ", ".join(str(b) for b in chunk))
            self.emit("cardinal_types_end:")
            self.emit(".set cardinal_types_len, cardinal_types_end - cardinal_types")
            self.emit(".globl cardinal_types_len")
        return "\n".join(self.lines) + "\n"

    def compile_function(self, fn: FnDef) -> None:
        if fn.mut_params:
            raise self.err("compiler spike does not yet support mutable parameters",
                           fn.body[0] if fn.body else None)
        self.fn = fn
        self.slots = 0
        self.scopes = [{}]
        self.loop_stack = []
        asm_name = self.asm_name(fn.name)
        self.return_label = self.label(f"ret_{asm_name}")
        self.require_scalar(fn.ret, fn.body[0] if fn.body else None, "return type")
        for _, pty in fn.params:
            self.require_scalar(pty, fn.body[0] if fn.body else None, "parameter type")

        body_lines_start = len(self.lines)
        # Reserve parameter slots and store incoming registers (SysV-style
        # independent integer/SSE register classes for this spike).
        param_stores: List[str] = []
        int_idx = 0
        float_idx = 0
        for pname, pty in fn.params:
            if pty in FLOAT_TYPES:
                if float_idx >= len(FLOAT_ARG_REGS):
                    raise self.err("compiler spike supports at most 8 float parameters", fn.body[0] if fn.body else None)
                reg = FLOAT_ARG_REGS[float_idx]
                float_idx += 1
            else:
                if int_idx >= len(ARG_REGS):
                    raise self.err("compiler spike supports at most 6 integer parameters", fn.body[0] if fn.body else None)
                reg = ARG_REGS[int_idx]
                int_idx += 1
            slot = self.alloc_slot()
            self.scopes[0][pname] = (slot, pty)
            if pty == F32:
                param_stores.append(f"  movss {reg}, -{slot}(%rbp)")
            elif pty == F64:
                param_stores.append(f"  movsd {reg}, -{slot}(%rbp)")
            elif pty == BOOL:
                param_stores.append(f"  movq {reg}, %rax")
                param_stores.append("  testq %rax, %rax")
                param_stores.append("  setne %al")
                param_stores.append("  movzbq %al, %rax")
                param_stores.append(f"  movq %rax, -{slot}(%rbp)")
            elif pty == CAP or int_bits(pty) == 64:
                param_stores.append(f"  movq {reg}, -{slot}(%rbp)")
            else:
                # Normalize incoming register values to the declared width so
                # externally supplied out-of-width values are truncated.
                param_stores.append(f"  movq {reg}, %rax")
                # Temporarily emit normalization into a local list so the
                # frame/prologue ordering stays intact.
                saved_lines = self.lines
                self.lines = []
                self.normalize(pty)
                param_stores.extend(self.lines)
                self.lines = saved_lines
                param_stores.append(f"  movq %rax, -{slot}(%rbp)")
        body_ty = self.compile_body(fn.body, expected=fn.ret)
        if body_ty == NEVER:
            pass
        elif fn.ret in FLOAT_TYPES:
            pass  # value already in xmm0
        elif fn.ret != VOID:
            self.normalize(fn.ret)
        else:
            self.emit("  xorl %eax, %eax")
        self.emit_label(self.return_label)
        self.emit("  movq %rbp, %rsp")
        self.emit("  popq %rbp")
        self.emit("  ret")

        body_lines = self.lines[body_lines_start:]
        self.lines = self.lines[:body_lines_start]
        frame = align_up(self.slots * 8, 16)
        self.emit(f".globl {asm_name}")
        self.emit(f"{asm_name}:")
        self.emit("  pushq %rbp")
        self.emit("  movq %rsp, %rbp")
        if frame > 0:
            self.emit(f"  subq ${frame}, %rsp")
        self.lines.extend(param_stores)
        self.lines.extend(body_lines)
        self.emit("")

    def alloc_slot(self) -> int:
        self.slots += 1
        return self.slots * 8

    def lookup_var(self, name: str, node: Any) -> Tuple[int, Type]:
        for scope in reversed(self.scopes):
            if name in scope:
                return scope[name]
        raise self.err(f"unknown local variable '{name}' in compiler", node)

    def compile_body(self, exprs: List[Any], expected: Optional[Type] = None) -> Type:
        if not exprs:
            self.emit("  xorl %eax, %eax")
            return VOID
        ty: Type = VOID
        for i, e in enumerate(exprs):
            ty = self.compile_expr(e, expected if i == len(exprs) - 1 else None)
        return ty

    def compile_expr(self, node: Any, expected: Optional[Type] = None) -> Type:
        ty = self.node_type(node)
        self.require_scalar(ty, node)
        if isinstance(node, bool):
            self.emit(f"  movq ${1 if node else 0}, %rax")
            return ty
        if isinstance(node, int):
            if -2147483648 <= node <= 2147483647:
                self.emit(f"  movq ${node}, %rax")
            else:
                self.emit(f"  movabsq ${node}, %rax")
            self.normalize(ty)
            return ty
        if isinstance(node, float):
            self.emit_float_literal(node, ty)
            return ty
        if isinstance(node, Symbol):
            slot, vty = self.lookup_var(str(node), node)
            self.emit_load_slot(slot, vty)
            return vty
        if not isinstance(node, SList) or not node:
            raise self.err("unsupported expression in compiler", node)
        head = node[0]
        if not isinstance(head, Symbol):
            raise self.err("expression head must be a symbol", node)
        h = str(head)

        if h in ("+", "-", "*", "/", "%"):
            return self.compile_arith(h, node, ty)
        if h in ("<", "<=", ">", ">=", "==", "!="):
            return self.compile_compare(h, node)
        if h in ("&&", "||"):
            return self.compile_logical(h, node)
        if h == "!":
            self.compile_expr(node[1])
            self.emit("  testq %rax, %rax")
            self.emit("  sete %al")
            self.emit("  movzbq %al, %rax")
            return BOOL
        if h in ("&", "|", "^", "<<", ">>"):
            return self.compile_bitwise(h, node, ty)
        if h == "as":
            return self.compile_cast(node, ty)
        if h == "let":
            self.compile_let(node, ty)
            return ty
        if h == "var":
            self.compile_var(node)
            return VOID
        if h == "set!":
            self.compile_expr(node[2])
            slot, vty = self.lookup_var(str(node[1]), node[1])
            if not self.is_float(vty):
                self.normalize(vty)
            self.emit_store_slot(slot, vty)
            self.emit("  xorl %eax, %eax")
            return VOID
        if h == "if":
            return self.compile_if(node, ty)
        if h == "cond":
            return self.compile_cond(node, ty)
        if h == "do":
            if len(node) == 1:
                self.emit("  xorl %eax, %eax")
                return VOID
            self.scopes.append({})
            t = self.compile_body(node[1:], ty)
            self.scopes.pop()
            return t
        if h == "while":
            self.compile_while(node)
            return VOID
        if h == "break":
            if not self.loop_stack:
                raise self.err("break outside loop", node)
            self.emit(f"  jmp {self.loop_stack[-1][1]}")
            return VOID
        if h == "continue":
            if not self.loop_stack:
                raise self.err("continue outside loop", node)
            self.emit(f"  jmp {self.loop_stack[-1][0]}")
            return VOID
        if h == "return":
            self.compile_expr(node[1])
            if self.fn is not None and not self.is_float(self.fn.ret):
                self.normalize(self.fn.ret)
            self.emit(f"  jmp {self.return_label}")
            return NEVER
        if h == "match":
            return self.compile_match(node, ty)
        if h in self.checked.functions or h in self.checked.externs:
            return self.compile_call(node, ty)
        raise self.err(f"compiler spike does not yet support form '{h}'", node)

    def normalize(self, ty: Type) -> None:
        if ty == BOOL:
            self.emit("  testq %rax, %rax")
            self.emit("  setne %al")
            self.emit("  movzbq %al, %rax")
            return
        if ty not in INT_TYPES:
            return
        bits = int_bits(ty)
        signed = ty in SIGNED_INT_TYPES
        if bits == 8:
            self.emit(f"  {'movsbq' if signed else 'movzbq'} %al, %rax")
        elif bits == 16:
            self.emit(f"  {'movswq' if signed else 'movzwq'} %ax, %rax")
        elif bits == 32:
            if signed:
                self.emit("  movslq %eax, %rax")
            else:
                self.emit("  movl %eax, %eax")

    def compile_arith(self, op: str, node: Any, ty: Type) -> Type:
        isf = self.is_float(ty)
        if isf and op == "%":
            raise self.err("compiler spike does not yet support float modulo", node)
        if len(node) == 2:
            self.compile_expr(node[1])
            if op == "-":
                if isf:
                    if ty == F32:
                        self.emit("  movl $2147483648, %eax")
                        self.emit("  movd %eax, %xmm1")
                        self.emit("  xorps %xmm1, %xmm0")
                    else:
                        self.emit("  movabsq $-9223372036854775808, %rax")
                        self.emit("  movq %rax, %xmm1")
                        self.emit("  xorpd %xmm1, %xmm0")
                else:
                    self.emit("  negq %rax")
            if not isf:
                self.normalize(ty)
            return ty
        if op in ("+", "*") and len(node) > 3:
            # Fold left-associatively.
            self.compile_expr(node[1])
            for arg in node[2:]:
                self.emit_push_value(ty)
                self.compile_expr(arg)
                if isf:
                    self.emit("  movaps %xmm0, %xmm1")
                    self.emit_pop_bits_to_rax()
                    self.emit("  movq %rax, %xmm0")
                    sfx = self.float_suffix(ty)
                    self.emit(f"  {'add' if op == '+' else 'mul'}{sfx} %xmm1, %xmm0")
                else:
                    self.emit("  movq %rax, %rcx")
                    self.emit("  popq %rax")
                    self.emit(f"  {'addq' if op == '+' else 'imulq'} %rcx, %rax")
                    self.normalize(ty)
            return ty
        self.compile_expr(node[1])
        self.emit_push_value(ty)
        self.compile_expr(node[2])
        if isf:
            self.emit("  movaps %xmm0, %xmm1")
            self.emit_pop_bits_to_rax()
            self.emit("  movq %rax, %xmm0")
            sfx = self.float_suffix(ty)
            mn = {"+": "add", "-": "sub", "*": "mul", "/": "div"}[op]
            self.emit(f"  {mn}{sfx} %xmm1, %xmm0")
            return ty
        self.emit("  movq %rax, %rcx")
        self.emit("  popq %rax")
        unsigned = ty in INT_TYPES and ty not in SIGNED_INT_TYPES
        if op == "+":
            self.emit("  addq %rcx, %rax")
        elif op == "-":
            self.emit("  subq %rcx, %rax")
        elif op == "*":
            self.emit("  imulq %rcx, %rax")
        elif op == "/":
            if unsigned:
                self.emit("  xorl %edx, %edx")
                self.emit("  divq %rcx")
            else:
                self.emit("  cqto")
                self.emit("  idivq %rcx")
        elif op == "%":
            if unsigned:
                self.emit("  xorl %edx, %edx")
                self.emit("  divq %rcx")
            else:
                self.emit("  cqto")
                self.emit("  idivq %rcx")
            self.emit("  movq %rdx, %rax")
        self.normalize(ty)
        return ty

    def compile_compare(self, op: str, node: Any) -> Type:
        lt = self.node_type(node[1])
        if self.is_float(lt):
            self.compile_expr(node[1])
            self.emit_push_value(lt)
            self.compile_expr(node[2])
            self.emit("  movaps %xmm0, %xmm1")
            self.emit_pop_bits_to_rax()
            self.emit("  movq %rax, %xmm0")
            self.emit(f"  ucomi{self.float_suffix(lt)} %xmm1, %xmm0")
            if op == "==":
                self.emit("  sete %al")
                self.emit("  setnp %cl")
                self.emit("  andb %cl, %al")
            elif op == "!=":
                self.emit("  setne %al")
                self.emit("  setp %cl")
                self.emit("  orb %cl, %al")
            elif op == "<":
                self.emit("  setb %al")
                self.emit("  setnp %cl")
                self.emit("  andb %cl, %al")
            elif op == "<=":
                self.emit("  setbe %al")
                self.emit("  setnp %cl")
                self.emit("  andb %cl, %al")
            elif op == ">":
                self.emit("  seta %al")
            else:
                self.emit("  setae %al")
            self.emit("  movzbq %al, %rax")
            return BOOL
        self.compile_expr(node[1])
        self.emit("  pushq %rax")
        self.compile_expr(node[2])
        self.emit("  movq %rax, %rcx")
        self.emit("  popq %rax")
        self.emit("  cmpq %rcx, %rax")
        if op == "==":
            cc = "e"
        elif op == "!=":
            cc = "ne"
        else:
            unsigned = lt in INT_TYPES and lt not in SIGNED_INT_TYPES
            if op == "<":
                cc = "b" if unsigned else "l"
            elif op == "<=":
                cc = "be" if unsigned else "le"
            elif op == ">":
                cc = "a" if unsigned else "g"
            else:
                cc = "ae" if unsigned else "ge"
        self.emit(f"  set{cc} %al")
        self.emit("  movzbq %al, %rax")
        return BOOL

    def compile_logical(self, op: str, node: Any) -> Type:
        short = self.label("short")
        end = self.label("end")
        self.compile_expr(node[1])
        self.emit("  testq %rax, %rax")
        self.emit(f"  {'je' if op == '&&' else 'jne'} {short}")
        self.compile_expr(node[2])
        self.emit("  testq %rax, %rax")
        self.emit("  setne %al")
        self.emit("  movzbq %al, %rax")
        self.emit(f"  jmp {end}")
        self.emit_label(short)
        self.emit(f"  movq ${0 if op == '&&' else 1}, %rax")
        self.emit_label(end)
        return BOOL

    def compile_bitwise(self, op: str, node: Any, ty: Type) -> Type:
        self.compile_expr(node[1])
        self.emit("  pushq %rax")
        self.compile_expr(node[2])
        self.emit("  movq %rax, %rcx")
        self.emit("  popq %rax")
        if op == "&":
            self.emit("  andq %rcx, %rax")
        elif op == "|":
            self.emit("  orq %rcx, %rax")
        elif op == "^":
            self.emit("  xorq %rcx, %rax")
        elif op == "<<":
            self.emit("  shlq %cl, %rax")
        else:
            unsigned = ty in INT_TYPES and ty not in SIGNED_INT_TYPES
            self.emit(f"  {'shrq' if unsigned else 'sarq'} %cl, %rax")
        self.normalize(ty)
        return ty

    def compile_cast(self, node: Any, ty: Type) -> Type:
        src = self.node_type(node[1])
        self.compile_expr(node[1])
        if src == ty:
            return ty
        if src == CAP and ty in INT_TYPES:
            self.normalize(ty)
            return ty
        if src in INT_TYPES and ty == CAP:
            return ty
        if src in INT_TYPES and ty in INT_TYPES:
            self.normalize(ty)
            return ty
        if src in INT_TYPES and ty in FLOAT_TYPES:
            # Signed/unsigned integer -> float. For unsigned 64 values, use
            # the standard split conversion; smaller unsigned values fit in
            # signed 64-bit after zero extension.
            if src in INT_TYPES and src not in SIGNED_INT_TYPES and int_bits(src) == 64:
                l_neg = self.label("cvtu64_neg")
                l_done = self.label("cvtu64_done")
                if ty == F32:
                    self.emit("  testq %rax, %rax")
                    self.emit(f"  js {l_neg}")
                    self.emit("  cvtsi2ssq %rax, %xmm0")
                    self.emit(f"  jmp {l_done}")
                    self.emit_label(l_neg)
                    self.emit("  movq %rax, %rcx")
                    self.emit("  andq $1, %rax")
                    self.emit("  shrq $1, %rcx")
                    self.emit("  orq %rcx, %rax")
                    self.emit("  cvtsi2ssq %rax, %xmm0")
                    self.emit("  addss %xmm0, %xmm0")
                    self.emit_label(l_done)
                else:
                    self.emit("  testq %rax, %rax")
                    self.emit(f"  js {l_neg}")
                    self.emit("  cvtsi2sdq %rax, %xmm0")
                    self.emit(f"  jmp {l_done}")
                    self.emit_label(l_neg)
                    self.emit("  movq %rax, %rcx")
                    self.emit("  andq $1, %rax")
                    self.emit("  shrq $1, %rcx")
                    self.emit("  orq %rcx, %rax")
                    self.emit("  cvtsi2sdq %rax, %xmm0")
                    self.emit("  addsd %xmm0, %xmm0")
                    self.emit_label(l_done)
            else:
                if ty == F32:
                    self.emit("  cvtsi2ssq %rax, %xmm0")
                else:
                    self.emit("  cvtsi2sdq %rax, %xmm0")
            return ty
        if src in FLOAT_TYPES and ty in INT_TYPES:
            if ty in UNSIGNED_INT_TYPES and int_bits(ty) == 64:
                l_big = self.label("f2u64_big")
                l_done = self.label("f2u64_done")
                if src == F32:
                    self.emit("  movl $1593835520, %eax")  # 2^63 as f32 bits
                    self.emit("  movd %eax, %xmm1")
                    self.emit("  ucomiss %xmm1, %xmm0")
                    self.emit(f"  jae {l_big}")
                    self.emit("  cvttss2siq %xmm0, %rax")
                    self.emit(f"  jmp {l_done}")
                    self.emit_label(l_big)
                    self.emit("  subss %xmm1, %xmm0")
                    self.emit("  cvttss2siq %xmm0, %rax")
                    self.emit("  movabsq $-9223372036854775808, %rcx")
                    self.emit("  xorq %rcx, %rax")
                else:
                    self.emit("  movabsq $0x43e0000000000000, %rax")  # 2^63
                    self.emit("  movq %rax, %xmm1")
                    self.emit("  ucomisd %xmm1, %xmm0")
                    self.emit(f"  jae {l_big}")
                    self.emit("  cvttsd2siq %xmm0, %rax")
                    self.emit(f"  jmp {l_done}")
                    self.emit_label(l_big)
                    self.emit("  subsd %xmm1, %xmm0")
                    self.emit("  cvttsd2siq %xmm0, %rax")
                    self.emit("  movabsq $-9223372036854775808, %rcx")
                    self.emit("  xorq %rcx, %rax")
                self.emit_label(l_done)
                return ty
            if src == F32:
                self.emit("  cvttss2siq %xmm0, %rax")
            else:
                self.emit("  cvttsd2siq %xmm0, %rax")
            self.normalize(ty)
            return ty
        if src in FLOAT_TYPES and ty in FLOAT_TYPES:
            if src == F32 and ty == F64:
                self.emit("  cvtss2sd %xmm0, %xmm0")
            elif src == F64 and ty == F32:
                self.emit("  cvtsd2ss %xmm0, %xmm0")
            return ty
        raise self.err(f"compiler spike cannot cast {type_name(src)} to {type_name(ty)}", node)

    def compile_let(self, node: Any, ty: Type) -> None:
        bindings = node[1]
        self.scopes.append({})
        try:
            for i in range(0, len(bindings), 2):
                name = str(bindings[i])
                self.compile_expr(bindings[i + 1])
                bty = self.node_type(bindings[i + 1])
                slot = self.alloc_slot()
                self.emit_store_slot(slot, bty)
                self.scopes[-1][name] = (slot, bty)
            self.compile_body(node[2:], ty)
        finally:
            self.scopes.pop()

    def compile_var(self, node: Any) -> None:
        name = str(node[1])
        if name in self.scopes[-1]:
            raise self.err(f"duplicate local binding '{name}'", node)
        self.compile_expr(node[3])
        vty = self.node_type(node[3])
        slot = self.alloc_slot()
        self.emit_store_slot(slot, vty)
        self.scopes[-1][name] = (slot, vty)
        self.emit("  xorl %eax, %eax")

    def compile_if(self, node: Any, ty: Type) -> Type:
        l_else = self.label("else")
        l_end = self.label("endif")
        self.compile_expr(node[1])
        self.emit("  testq %rax, %rax")
        self.emit(f"  je {l_else}")
        self.scopes.append({})
        self.compile_expr(node[2], ty)
        self.scopes.pop()
        self.emit(f"  jmp {l_end}")
        self.emit_label(l_else)
        if len(node) == 4:
            self.scopes.append({})
            self.compile_expr(node[3], ty)
            self.scopes.pop()
        else:
            self.emit("  xorl %eax, %eax")
        self.emit_label(l_end)
        return ty

    def compile_cond(self, node: Any, ty: Type) -> Type:
        l_end = self.label("cond_end")
        for clause in node[1:]:
            test, expr = clause[0], clause[1]
            if isinstance(test, Symbol) and test == "else":
                self.scopes.append({})
                self.compile_expr(expr, ty)
                self.scopes.pop()
                self.emit(f"  jmp {l_end}")
                continue
            l_next = self.label("cond_next")
            self.compile_expr(test)
            self.emit("  testq %rax, %rax")
            self.emit(f"  je {l_next}")
            self.scopes.append({})
            self.compile_expr(expr, ty)
            self.scopes.pop()
            self.emit(f"  jmp {l_end}")
            self.emit_label(l_next)
        self.emit("  xorl %eax, %eax")
        self.emit_label(l_end)
        return ty

    def compile_while(self, node: Any) -> None:
        l_start = self.label("while")
        l_end = self.label("while_end")
        self.loop_stack.append((l_start, l_end))
        self.emit_label(l_start)
        self.compile_expr(node[1])
        self.emit("  testq %rax, %rax")
        self.emit(f"  je {l_end}")
        self.scopes.append({})
        for e in node[2:]:
            self.compile_expr(e)
        self.scopes.pop()
        self.emit(f"  jmp {l_start}")
        self.emit_label(l_end)
        self.loop_stack.pop()

    def compile_match(self, node: Any, ty: Type) -> Type:
        scrut = node[1]
        scrut_ty = self.node_type(scrut)
        if not (scrut_ty in INT_TYPES or scrut_ty == BOOL):
            raise self.err(
                f"compiler spike does not yet support match on {type_name(scrut_ty)}",
                node)
        self.compile_expr(scrut)
        scrut_slot = self.alloc_slot()
        self.emit_store_slot(scrut_slot, scrut_ty)
        l_end = self.label("match_end")
        for clause in node[2:]:
            pat = clause[0]
            l_next = self.label("match_next")
            self.scopes.append({})
            try:
                if isinstance(pat, Symbol):
                    if pat != "_":
                        slot = self.alloc_slot()
                        self.emit_load_slot(scrut_slot, scrut_ty)
                        self.emit_store_slot(slot, scrut_ty)
                        self.scopes[-1][str(pat)] = (slot, scrut_ty)
                elif isinstance(pat, bool):
                    self.emit_load_slot(scrut_slot, scrut_ty)
                    self.emit(f"  cmpq ${1 if pat else 0}, %rax")
                    self.emit(f"  jne {l_next}")
                elif isinstance(pat, int) and not isinstance(pat, bool):
                    self.emit_load_slot(scrut_slot, scrut_ty)
                    if -2147483648 <= pat <= 2147483647:
                        self.emit(f"  movq ${pat}, %rcx")
                    else:
                        self.emit(f"  movabsq ${pat}, %rcx")
                    self.emit("  cmpq %rcx, %rax")
                    self.emit(f"  jne {l_next}")
                else:
                    raise self.err(
                        f"compiler spike does not yet support match pattern {pat!r}", pat)
                self.compile_body(clause[1:], ty)
                self.emit(f"  jmp {l_end}")
            finally:
                self.scopes.pop()
            self.emit_label(l_next)
        if ty in FLOAT_TYPES:
            self.emit("  xorps %xmm0, %xmm0")
        else:
            self.emit("  xorl %eax, %eax")
        self.emit_label(l_end)
        return ty

    def compile_call(self, node: Any, ty: Type) -> Type:
        name = str(node[0])
        args = node[1:]
        if name in self.checked.functions:
            fn = self.checked.functions[name]
            params = fn.params
            ret = fn.ret
        else:
            fn = self.checked.externs[name]
            params = fn.params
            ret = fn.ret
        arg_types = [self.node_type(a) for a in args]
        int_count = sum(1 for t in arg_types if t not in FLOAT_TYPES)
        float_count = sum(1 for t in arg_types if t in FLOAT_TYPES)
        if int_count > len(ARG_REGS):
            raise self.err("compiler spike supports at most 6 integer call arguments", node)
        if float_count > len(FLOAT_ARG_REGS):
            raise self.err("compiler spike supports at most 8 float call arguments", node)
        for a, aty in zip(args, arg_types):
            self.require_scalar(aty, a, "argument type")
        # Evaluate right-to-left and push values, then pop into the proper
        # integer/SSE register classes in argument order.
        for a in reversed(args):
            self.compile_expr(a)
            aty = self.node_type(a)
            self.emit_push_value(aty)
        ii = 0
        fi = 0
        for aty in arg_types:
            if aty in FLOAT_TYPES:
                self.emit(f"  popq %rax")
                if aty == F32:
                    self.emit(f"  movd %eax, {FLOAT_ARG_REGS[fi]}")
                else:
                    self.emit(f"  movq %rax, {FLOAT_ARG_REGS[fi]}")
                fi += 1
            else:
                self.emit(f"  popq {ARG_REGS[ii]}")
                ii += 1
        self.emit(f"  call {self.asm_name(name)}")
        if ret in FLOAT_TYPES:
            pass
        elif ret != VOID:
            self.normalize(ret)
        return ret


def compile_source(source: str, filename: str = "<input>") -> str:
    program = Program(source, filename)
    return Compiler(program).compile()


def main(argv: List[str]) -> int:
    if len(argv) < 2:
        print("usage: compiler.py <file.cardl> [-o out.s]", file=sys.stderr)
        return 2
    in_path = argv[1]
    out_path = None
    if "-o" in argv[2:]:
        i = argv[2:].index("-o") + 3
        if i >= len(argv):
            print("missing output path after -o", file=sys.stderr)
            return 2
        out_path = argv[i]
    try:
        src = Path(in_path).read_text(encoding="utf-8")
        asm = compile_source(src, in_path)
        if out_path is not None:
            Path(out_path).write_text(asm, encoding="utf-8")
        else:
            sys.stdout.write(asm)
        return 0
    except CardinalError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
