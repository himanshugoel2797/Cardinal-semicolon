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
    StructType,
    EnumType,
    VecType,
    PrimType,
    int_bits,
    SIGNED_INT_TYPES,
    type_name,
    CardinalError,
)


class CompileError(CardinalError):
    pass


ARG_REGS = ["%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"]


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
        return ty in INT_TYPES or ty in (BOOL, VOID)

    def require_scalar(self, ty: Type, node: Any, what: str = "expression") -> None:
        if not self.is_supported_scalar(ty):
            raise self.err(f"compiler spike does not yet support {what} of type {type_name(ty)}", node)

    def compile(self) -> str:
        self.emit(".text")
        # Emit functions in source order.
        for name, fn in self.checked.functions.items():
            self.compile_function(fn)
        # Declare externs for the assembler (no code emitted here).
        for name in self.checked.externs:
            self.emit(f".extern {self.asm_name(name)}")
        return "\n".join(self.lines) + "\n"

    def compile_function(self, fn: FnDef) -> None:
        self.fn = fn
        self.slots = 0
        self.scopes = [{}]
        self.loop_stack = []
        asm_name = self.asm_name(fn.name)
        self.return_label = self.label(f"ret_{asm_name}")
        if len(fn.params) > len(ARG_REGS):
            raise self.err("compiler spike supports at most 6 parameters", fn.body[0] if fn.body else None)
        self.require_scalar(fn.ret, fn.body[0] if fn.body else None, "return type")
        for _, pty in fn.params:
            self.require_scalar(pty, fn.body[0] if fn.body else None, "parameter type")

        body_lines_start = len(self.lines)
        # Reserve parameter slots and store incoming registers.
        param_stores: List[str] = []
        for i, (pname, pty) in enumerate(fn.params):
            slot = self.alloc_slot()
            self.scopes[0][pname] = (slot, pty)
            param_stores.append(f"  movq {ARG_REGS[i]}, -{slot}(%rbp)")
        body_ty = self.compile_body(fn.body, expected=fn.ret)
        if fn.ret != VOID:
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
            raise self.err("compiler spike does not yet support float codegen", node)
        if isinstance(node, Symbol):
            slot, vty = self.lookup_var(str(node), node)
            self.emit(f"  movq -{slot}(%rbp), %rax")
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
            self.compile_expr(node[1])
            self.normalize(ty)
            return ty
        if h == "let":
            self.compile_let(node, ty)
            return ty
        if h == "var":
            self.compile_var(node)
            return VOID
        if h == "set!":
            self.compile_expr(node[2])
            slot, vty = self.lookup_var(str(node[1]), node[1])
            self.normalize(vty)
            self.emit(f"  movq %rax, -{slot}(%rbp)")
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
            if self.fn is not None:
                self.normalize(self.fn.ret)
            self.emit(f"  jmp {self.return_label}")
            return VOID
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
        if len(node) == 2:
            self.compile_expr(node[1])
            if op == "-":
                self.emit("  negq %rax")
            self.normalize(ty)
            return ty
        if op in ("+", "*") and len(node) > 3:
            # Fold left-associatively.
            self.compile_expr(node[1])
            for arg in node[2:]:
                self.emit("  pushq %rax")
                self.compile_expr(arg)
                self.emit("  movq %rax, %rcx")
                self.emit("  popq %rax")
                self.emit(f"  {'addq' if op == '+' else 'imulq'} %rcx, %rax")
                self.normalize(ty)
            return ty
        self.compile_expr(node[1])
        self.emit("  pushq %rax")
        self.compile_expr(node[2])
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

    def compile_let(self, node: Any, ty: Type) -> None:
        bindings = node[1]
        self.scopes.append({})
        try:
            for i in range(0, len(bindings), 2):
                name = str(bindings[i])
                self.compile_expr(bindings[i + 1])
                bty = self.node_type(bindings[i + 1])
                slot = self.alloc_slot()
                self.emit(f"  movq %rax, -{slot}(%rbp)")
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
        self.emit(f"  movq %rax, -{slot}(%rbp)")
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
        if len(args) > len(ARG_REGS):
            raise self.err("compiler spike supports at most 6 call arguments", node)
        for a, (_, pty) in zip(args, params):
            aty = self.node_type(a)
            self.require_scalar(aty, a, "argument type")
        # Evaluate right-to-left and push, then pop into argument registers so
        # arg0 lands in rdi.
        for a in reversed(args):
            self.compile_expr(a)
            self.emit("  pushq %rax")
        for i in range(len(args)):
            self.emit(f"  popq {ARG_REGS[i]}")
        self.emit(f"  call {self.asm_name(name)}")
        if ret != VOID:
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
