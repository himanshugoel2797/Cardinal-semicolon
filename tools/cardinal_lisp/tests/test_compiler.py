import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
from compiler import CompileError, compile_source  # noqa: E402
from interpreter import (  # noqa: E402
    CardinalError,
    ParseError,
    Program,
    TypeError_,
)

ARG_REGS = ["%rdi", "%rsi", "%rdx", "%rcx", "%r8", "%r9"]
FLOAT_REGS = ["%xmm0", "%xmm1", "%xmm2", "%xmm3", "%xmm4", "%xmm5", "%xmm6", "%xmm7"]
SYMBOL_RE = re.compile(r"^[A-Za-z_.][A-Za-z0-9_.]*$")


def _has_insn(asm: str, mnemonic: str) -> bool:
    return re.search(rf"(?m)^\s*{re.escape(mnemonic)}(?:\s|$)", asm) is not None


def _function_asm(asm: str, name: str) -> str:
    lines = asm.splitlines()
    start = None
    marker = f".globl {name}"
    for i, line in enumerate(lines):
        if line.strip() == marker:
            start = i
            break
    if start is None:
        raise AssertionError(f"missing function symbol {name!r} in assembly:\n{asm}")
    end = len(lines)
    for j in range(start + 1, len(lines)):
        if lines[j].startswith(".globl ") or lines[j].startswith(".extern "):
            end = j
            break
    return "\n".join(lines[start:end])


class CompilerTests(unittest.TestCase):
    def _assert_structural_assembly(self, asm: str) -> None:
        self.assertTrue(asm.startswith(".text\n"), asm[:80])
        labels = []
        for raw in asm.splitlines():
            line = raw.strip()
            if not line:
                continue
            if line.endswith(":"):
                sym = line[:-1]
                self.assertRegex(
                    sym,
                    SYMBOL_RE,
                    f"invalid assembly label {sym!r}",
                )
                labels.append(sym)
            elif line.startswith(".globl ") or line.startswith(".extern "):
                sym = line.split(None, 1)[1].strip()
                self.assertRegex(sym, SYMBOL_RE, f"invalid assembly symbol {sym!r}")
        self.assertEqual(
            len(labels),
            len(set(labels)),
            f"duplicate labels in assembly: {sorted({x for x in labels if labels.count(x) > 1})}",
        )
        defined = set(labels)
        for line in asm.splitlines():
            m = re.match(r"^\s*(j[a-z]+)\s+([A-Za-z_.][A-Za-z0-9_.]*)\s*$", line)
            if m and m.group(2).startswith(".L"):
                self.assertIn(
                    m.group(2),
                    defined,
                    f"jump to undefined local label {m.group(2)!r}",
                )
            m = re.match(r"^\s*call\s+([A-Za-z_.][A-Za-z0-9_.]*)\s*$", line)
            if m:
                self.assertRegex(m.group(1), SYMBOL_RE, f"invalid call target {m.group(1)!r}")

    def _assert_assembles_with_clang(self, asm: str) -> None:
        clang = shutil.which("clang")
        if clang is None:
            return
        with tempfile.TemporaryDirectory() as td:
            sp = os.path.join(td, "out.s")
            op = os.path.join(td, "out.o")
            with open(sp, "w", encoding="utf-8") as f:
                f.write(asm)
            result = subprocess.run(
                [clang, "--target=x86_64-elf", "-c", sp, "-o", op],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            self.assertEqual(
                result.returncode,
                0,
                f"clang failed to assemble generated code:\n{result.stderr}\n{asm[:4000]}",
            )
            self.assertTrue(os.path.exists(op))

    def _compile_ok(self, src: str) -> str:
        asm = compile_source(src, "test.cardl")
        self._assert_structural_assembly(asm)
        self._assert_assembles_with_clang(asm)
        return asm

    # ------------------------------------------------------------------
    # Integer / bool core
    # ------------------------------------------------------------------

    def test_integer_arithmetic_literals_and_normalization(self):
        src = """
        (module int-arith)
        (fn add [a i64 b i64] -> i64 (+ a b))
        (fn sub [a i64 b i64] -> i64 (- a b))
        (fn mul [a i64 b i64] -> i64 (* a b))
        (fn divs [a i64 b i64] -> i64 (/ a b))
        (fn mods [a i64 b i64] -> i64 (% a b))
        (fn divu [a u64 b u64] -> u64 (/ a b))
        (fn modu [a u64 b u64] -> u64 (% a b))
        (fn neg [a i64] -> i64 (- a))
        (fn nary_add [a i64 b i64 c i64] -> i64 (+ a b c))
        (fn nary_mul [a i64 b i64 c i64] -> i64 (* a b c))
        (fn add8 [a i8 b i8] -> i8 (+ a b))
        (fn add16 [a i16 b i16] -> i16 (+ a b))
        (fn add32 [a i32 b i32] -> i32 (+ a b))
        (fn addu32 [a u32 b u32] -> u32 (+ a b))
        (fn lit_min [] -> i64 -9223372036854775808)
        (fn lit_max [] -> i64 9223372036854775807)
        (fn lit_u64max [] -> u64 18446744073709551615)
        (fn lit_small [] -> i64 -2147483648)
        (fn lit_big [] -> i64 2147483648)
        """
        asm = self._compile_ok(src)
        for insn in ("addq", "subq", "imulq", "idivq", "divq", "cqto", "negq"):
            self.assertTrue(_has_insn(asm, insn), f"missing {insn}\n{asm}")
        self.assertTrue(_has_insn(asm, "xorl"), asm)
        self.assertIn("xorl %edx, %edx", asm)
        self.assertIn("addq", _function_asm(asm, "nary_add"))
        self.assertIn("imulq", _function_asm(asm, "nary_mul"))
        self.assertIn("movsbq %al, %rax", _function_asm(asm, "add8"))
        self.assertIn("movswq %ax, %rax", _function_asm(asm, "add16"))
        self.assertIn("movslq %eax, %rax", _function_asm(asm, "add32"))
        self.assertIn("movl %eax, %eax", _function_asm(asm, "addu32"))
        self.assertIn("movabsq $-9223372036854775808, %rax", _function_asm(asm, "lit_min"))
        self.assertIn("movabsq $9223372036854775807, %rax", _function_asm(asm, "lit_max"))
        self.assertIn("movabsq $18446744073709551615, %rax", _function_asm(asm, "lit_u64max"))
        self.assertIn("movq $-2147483648, %rax", _function_asm(asm, "lit_small"))
        self.assertIn("movabsq $2147483648, %rax", _function_asm(asm, "lit_big"))

    def test_integer_comparisons_signed_unsigned_and_equality(self):
        src = """
        (fn cmps [a i64 b i64] -> bool
          (&& (&& (< a b) (<= a b)) (&& (> a b) (>= a b))))
        (fn cmpu [a u32 b u32] -> bool
          (&& (&& (< a b) (<= a b)) (&& (> a b) (>= a b))))
        (fn eqs [a i64 b i64] -> bool (== a b))
        (fn nes [a i64 b i64] -> bool (!= a b))
        """
        asm = self._compile_ok(src)
        signed = _function_asm(asm, "cmps")
        unsigned = _function_asm(asm, "cmpu")
        for insn in ("setl", "setle", "setg", "setge"):
            self.assertTrue(_has_insn(signed, insn), f"missing signed {insn}\n{signed}")
        for insn in ("setb", "setbe", "seta", "setae"):
            self.assertTrue(_has_insn(unsigned, insn), f"missing unsigned {insn}\n{unsigned}")
        for insn in ("setb", "setbe", "seta", "setae"):
            self.assertFalse(_has_insn(signed, insn), f"unexpected unsigned {insn}\n{signed}")
        for insn in ("setl", "setle", "setg", "setge"):
            self.assertFalse(_has_insn(unsigned, insn), f"unexpected signed {insn}\n{unsigned}")
        self.assertTrue(_has_insn(_function_asm(asm, "eqs"), "sete"))
        self.assertTrue(_has_insn(_function_asm(asm, "nes"), "setne"))
        self.assertIn("movzbq %al, %rax", _function_asm(asm, "eqs"))

    def test_bool_logic_bitwise_and_shifts(self):
        src = """
        (fn logic [a bool b bool] -> bool (&& (|| a b) (! b)))
        (fn btrue [] -> bool true)
        (fn bfalse [] -> bool false)
        (fn bits [a u32 b u32] -> u32 (^ (| (& a b) (<< a b)) (>> a b)))
        (fn shr_s [a i32 b i32] -> i32 (>> a b))
        (fn shr_u [a u32 b u32] -> u32 (>> a b))
        (fn shl_u [a u8 b u8] -> u8 (<< a b))
        """
        asm = self._compile_ok(src)
        logic = _function_asm(asm, "logic")
        for insn in ("testq", "sete", "setne", "movzbq", "je", "jne"):
            self.assertTrue(_has_insn(logic, insn), f"missing {insn}\n{logic}")
        self.assertIn("movq $1, %rax", _function_asm(asm, "btrue"))
        self.assertIn("movq $0, %rax", _function_asm(asm, "bfalse"))
        bits = _function_asm(asm, "bits")
        for insn in ("andq", "orq", "xorq", "shlq", "shrq"):
            self.assertTrue(_has_insn(bits, insn), f"missing {insn}\n{bits}")
        self.assertTrue(_has_insn(_function_asm(asm, "shr_s"), "sarq"))
        self.assertTrue(_has_insn(_function_asm(asm, "shr_u"), "shrq"))
        shl_u = _function_asm(asm, "shl_u")
        self.assertTrue(_has_insn(shl_u, "shlq"))
        self.assertIn("movzbq %al, %rax", shl_u)

    def test_integer_casts_between_widths(self):
        src = """
        (fn cast_i8 [x i64] -> i8 (as x i8))
        (fn cast_u8 [x i64] -> u8 (as x u8))
        (fn cast_i16 [x i64] -> i16 (as x i16))
        (fn cast_u16 [x i64] -> u16 (as x u16))
        (fn cast_i32 [x i64] -> i32 (as x i32))
        (fn cast_u32 [x i64] -> u32 (as x u32))
        (fn cast_i64 [x u64] -> i64 (as x i64))
        (fn cast_u64 [x i64] -> u64 (as x u64))
        (fn cast_usize [x i64] -> usize (as x usize))
        (fn cast_lit_u8 [] -> u8 (as 300 u8))
        (fn cast_lit_i8 [] -> i8 (as 200 i8))
        """
        asm = self._compile_ok(src)
        self.assertIn("movsbq %al, %rax", _function_asm(asm, "cast_i8"))
        self.assertIn("movzbq %al, %rax", _function_asm(asm, "cast_u8"))
        self.assertIn("movswq %ax, %rax", _function_asm(asm, "cast_i16"))
        self.assertIn("movzwq %ax, %rax", _function_asm(asm, "cast_u16"))
        self.assertIn("movslq %eax, %rax", _function_asm(asm, "cast_i32"))
        self.assertIn("movl %eax, %eax", _function_asm(asm, "cast_u32"))
        self.assertIn("movzbq %al, %rax", _function_asm(asm, "cast_lit_u8"))
        self.assertIn("movsbq %al, %rax", _function_asm(asm, "cast_lit_i8"))

    def test_recursion_six_args_externs_and_hyphenated_names(self):
        src = """
        (module calls)
        (extern "cardinal" host-add [a i64 b i64] -> i64)
        (extern "cardinal" host-ping [] -> void)
        (fn fact [n i64] -> i64
          (if (== n 0) 1 (* n (fact (- n 1)))))
        (fn add-six [a i64 b i64 c i64 d i64 e i64 f i64] -> i64
          (+ (+ a b) (+ (+ c d) (+ e f))))
        (fn call-six [] -> i64 (add-six 1 2 3 4 5 6))
        (fn use-extern [x i64] -> i64 (host-add x 5))
        (fn use-void [] -> void (host-ping))
        (fn is-even? [n i64] -> bool (== (% n 2) 0))
        (fn neg! [x i64] -> i64 (- x))
        (fn call-hyphen [] -> i64
          (if (is-even? 4) (neg! (add-six 1 2 3 4 5 6)) 0))
        (fn local-hyphen [my-arg i64] -> i64 my-arg)
        """
        asm = self._compile_ok(src)
        self.assertIn("call fact", asm)
        self.assertIn("call add_six", asm)
        self.assertIn("call host_add", asm)
        self.assertIn("call host_ping", asm)
        self.assertIn("call is_even_", asm)
        self.assertIn("call neg_", asm)
        self.assertIn(".extern host_add", asm)
        self.assertIn(".extern host_ping", asm)
        self.assertIn(".globl is_even_", asm)
        self.assertIn(".globl neg_", asm)
        self.assertIn(".globl local_hyphen", asm)
        for raw in ("is-even?", "neg!", "host-add", "add-six", "local-hyphen", "my-arg"):
            self.assertNotIn(raw, asm)
        six = _function_asm(asm, "add_six")
        for reg in ARG_REGS:
            self.assertIn(f"movq {reg}, -", six)
        call_six = _function_asm(asm, "call_six")
        for reg in ARG_REGS:
            self.assertIn(f"popq {reg}", call_six)

    def test_scalar_match_patterns(self):
        src = """
        (fn m_lit [x i64] -> i64 (match x (0 10) (1 20) (_ 30)))
        (fn m_neg [x i64] -> i64 (match x (-5 1) (_ 2)))
        (fn m_bool [x bool] -> i64 (match x (true 1) (false 0)))
        (fn m_bind [x i64] -> i64 (match x (v (+ v 1)) (0 0)))
        (fn m_u64 [x u64] -> i64
          (match x (18446744073709551615 1) (_ 2)))
        """
        asm = self._compile_ok(src)
        lit = _function_asm(asm, "m_lit")
        self.assertTrue(_has_insn(lit, "cmpq"))
        self.assertIn("jne", lit)
        self.assertIn("movq $0, %rcx", lit)
        self.assertIn("movq $-5, %rcx", _function_asm(asm, "m_neg"))
        self.assertIn("cmpq $1, %rax", _function_asm(asm, "m_bool"))
        bind = _function_asm(asm, "m_bind")
        self.assertIn("movq -", bind)
        self.assertTrue(_has_insn(bind, "addq"))
        self.assertIn("movabsq $18446744073709551615, %rcx",
                      _function_asm(asm, "m_u64"))

    def test_control_flow_constructs(self):
        src = """
        (fn flow [n i64] -> i64
          (do
            (var i i64 0)
            (var s i64 0)
            (while (< i n)
              (set! i (+ i 1))
              (if (== i 2) (continue) (do))
              (if (> i 7) (break) (do))
              (set! s (+ s i)))
            (let [a (cond ((< s 0) -1) ((== s 0) 0) (else 1))]
              (if (== a 0) (return 0) (do))
              (+ s a))))
        (fn nested [n i64] -> i64
          (do
            (var i i64 0)
            (var s i64 0)
            (while (< i n)
              (set! i (+ i 1))
              (while true (break))
              (set! s (+ s i)))
            s))
        (fn void_do [] -> void (do))
        (fn void_if [x bool] -> void (if x (do) (do)))
        """
        asm = self._compile_ok(src)
        flow = _function_asm(asm, "flow")
        for label_pat in (
            r"\.Lwhile_\d+:",
            r"\.Lwhile_end_\d+:",
            r"\.Lelse_\d+:",
            r"\.Lendif_\d+:",
            r"\.Lcond_next_\d+:",
            r"\.Lcond_end_\d+:",
        ):
            self.assertRegex(flow, label_pat)
        self.assertRegex(flow, r"jmp \.Lwhile_\d+")
        self.assertRegex(flow, r"jmp \.Lwhile_end_\d+")
        self.assertRegex(flow, r"jmp \.Lret_flow_\d+")
        nested = _function_asm(asm, "nested")
        self.assertGreaterEqual(len(re.findall(r"^\.Lwhile_\d+:$", nested, re.M)), 2)
        self.assertGreaterEqual(len(re.findall(r"^\.Lwhile_end_\d+:$", nested, re.M)), 2)
        self.assertIn("xorl %eax, %eax", _function_asm(asm, "void_do"))
        self.assertRegex(_function_asm(asm, "void_if"), r"\.Lelse_\d+:")

    # ------------------------------------------------------------------
    # Floats
    # ------------------------------------------------------------------

    def test_cap_scalar_support(self):
        src = """
        (fn cap_to_u64 [c cap] -> u64 (as c u64))
        (fn u64_to_cap [x u64] -> cap (as x cap))
        (fn cap_eq [a cap b cap] -> bool (== a b))
        (fn cap_ne [a cap b cap] -> bool (!= a b))
        (fn cap_echo [c cap] -> cap c)
        (fn cap_call [c cap] -> bool (== (cap_echo c) c))
        """
        asm = self._compile_ok(src)
        self.assertIn("movq %rdi, -8(%rbp)", _function_asm(asm, "cap_to_u64"))
        self.assertIn("movq -8(%rbp), %rax", _function_asm(asm, "cap_to_u64"))
        self.assertIn("movq %rdi, -8(%rbp)", _function_asm(asm, "cap_echo"))
        self.assertTrue(_has_insn(_function_asm(asm, "cap_eq"), "sete"))
        self.assertTrue(_has_insn(_function_asm(asm, "cap_ne"), "setne"))
        self.assertIn("call cap_echo", _function_asm(asm, "cap_call"))

    def test_float_arithmetic_literals_and_casts(self):
        src = """
        (fn fadd [a f64 b f64] -> f64 (+ a b))
        (fn fsub [a f64 b f64] -> f64 (- a b))
        (fn fmul [a f64 b f64] -> f64 (* a b))
        (fn fdiv [a f64 b f64] -> f64 (/ a b))
        (fn fneg [a f64] -> f64 (- a))
        (fn fadd32 [a f32 b f32] -> f32 (+ a b))
        (fn fsub32 [a f32 b f32] -> f32 (- a b))
        (fn fmul32 [a f32 b f32] -> f32 (* a b))
        (fn fdiv32 [a f32 b f32] -> f32 (/ a b))
        (fn fneg32 [a f32] -> f32 (- a))
        (fn fnary [a f64 b f64 c f64] -> f64 (+ a b c))
        (fn fnarym [a f64 b f64 c f64] -> f64 (* a b c))
        (fn fnary32 [a f32 b f32 c f32] -> f32 (+ a b c))
        (fn f32lit [x f32] -> f32 (+ x 1.5))
        (fn f32lit2 [x f32] -> f32 (+ 1.5 x))
        (fn f64lit [x f64] -> f64 (+ 1.5 x))
        (fn lit64 [] -> f64 1.5)
        (fn lit64n [] -> f64 -1.5)
        (fn lit64zero [] -> f64 0.0)
        (fn lit64nz [] -> f64 -0.0)
        (fn lit32 [] -> f32 1.5)
        (fn lit32n [] -> f32 -1.5)
        (fn lit32nz [] -> f32 -0.0)
        (fn early [x f64] -> f64
          (do (if (< x 0.0) (return (- x)) (do)) x))
        (fn fcond [x f64] -> f64 (cond ((< x 0.0) (- x)) (else x)))
        (fn fif [x f64] -> f64 (if (< x 0.0) (- x) x))
        (fn fvar [x f64] -> f64
          (do (var y f64 0.0) (set! y (+ x 1.5)) y))
        (fn fvar32 [x f32] -> f32
          (do (var y f32 (as 0.0 f32)) (set! y (+ x (as 1.0 f32))) y))
        (fn flet [x f64] -> f64
          (let [y (+ x 1.0) z (* x 2.0)] (+ y z)))
        (fn flet32 [x f32] -> f32
          (let [y (+ x (as 1.0 f32)) z (* x (as 2.0 f32))] (+ y z)))
        """
        asm = self._compile_ok(src)
        for fn, insn in (
            ("fadd", "addsd"),
            ("fsub", "subsd"),
            ("fmul", "mulsd"),
            ("fdiv", "divsd"),
            ("fneg", "xorpd"),
            ("fadd32", "addss"),
            ("fsub32", "subss"),
            ("fmul32", "mulss"),
            ("fdiv32", "divss"),
            ("fneg32", "xorps"),
        ):
            body = _function_asm(asm, fn)
            self.assertTrue(_has_insn(body, insn), f"{fn} missing {insn}\n{body}")
        self.assertFalse(_has_insn(_function_asm(asm, "fadd"), "addss"))
        self.assertFalse(_has_insn(_function_asm(asm, "fadd32"), "addsd"))
        self.assertGreaterEqual(_function_asm(asm, "fnary").count("addsd"), 2)
        self.assertGreaterEqual(_function_asm(asm, "fnarym").count("mulsd"), 2)
        self.assertGreaterEqual(_function_asm(asm, "fnary32").count("addss"), 2)
        self.assertTrue(_has_insn(_function_asm(asm, "f32lit"), "addss"))
        self.assertFalse(_has_insn(_function_asm(asm, "f32lit"), "addsd"))
        self.assertTrue(_has_insn(_function_asm(asm, "f32lit2"), "addss"))
        self.assertFalse(_has_insn(_function_asm(asm, "f32lit2"), "addsd"))
        self.assertTrue(_has_insn(_function_asm(asm, "f64lit"), "addsd"))
        self.assertFalse(_has_insn(_function_asm(asm, "f64lit"), "addss"))

        f32_bits = lambda v: struct.unpack("<I", struct.pack("<f", v))[0]
        f64_bits = lambda v: struct.unpack("<Q", struct.pack("<d", v))[0]

        self.assertIn(f"movl ${f32_bits(1.5)}, %eax", _function_asm(asm, "lit32"))
        self.assertIn("movd %eax, %xmm0", _function_asm(asm, "lit32"))
        self.assertIn(f"movl ${f32_bits(-1.5)}, %eax", _function_asm(asm, "lit32n"))
        self.assertIn(f"movl ${f32_bits(-0.0)}, %eax", _function_asm(asm, "lit32nz"))
        self.assertIn(f"movabsq ${f64_bits(1.5)}, %rax", _function_asm(asm, "lit64"))
        self.assertIn("movq %rax, %xmm0", _function_asm(asm, "lit64"))
        self.assertIn(f"movabsq ${f64_bits(-1.5)}, %rax", _function_asm(asm, "lit64n"))
        self.assertIn(f"movabsq ${f64_bits(-0.0)}, %rax", _function_asm(asm, "lit64nz"))
        self.assertIn("movl $0, %eax", _function_asm(asm, "lit64zero"))
        early = _function_asm(asm, "early")
        self.assertRegex(early, r"jmp \.Lret_early_\d+")
        self.assertTrue(_has_insn(early, "xorpd"))
        self.assertIn("movsd %xmm0, -", _function_asm(asm, "fvar"))
        self.assertIn("movsd -", _function_asm(asm, "fvar"))
        self.assertIn("movss %xmm0, -", _function_asm(asm, "fvar32"))
        self.assertIn("movss -", _function_asm(asm, "fvar32"))
        self.assertTrue(_has_insn(_function_asm(asm, "flet"), "addsd"))
        self.assertTrue(_has_insn(_function_asm(asm, "flet32"), "addss"))

    def test_float_comparisons_and_nan_handling(self):
        src = """
        (fn fcmp64 [a f64 b f64] -> bool
          (&& (&& (< a b) (<= a b)) (&& (> a b) (>= a b))))
        (fn fcmp_eq [a f64 b f64] -> bool (&& (== a b) (!= a b)))
        (fn fcmp32 [a f32 b f32] -> bool (&& (< a b) (>= a b)))
        (fn fcmp32eq [a f32 b f32] -> bool (&& (== a b) (!= a b)))
        (fn nan_eq [x f64] -> bool (== x (/ 0.0 0.0)))
        (fn nan_ne [x f64] -> bool (!= x (/ 0.0 0.0)))
        (fn nan_lt [x f64] -> bool (< x (/ 0.0 0.0)))
        (fn nan_le [x f64] -> bool (<= x (/ 0.0 0.0)))
        """
        asm = self._compile_ok(src)
        c64 = _function_asm(asm, "fcmp64")
        for insn in ("ucomisd", "setb", "setbe", "seta", "setae", "setnp"):
            self.assertTrue(_has_insn(c64, insn), f"missing {insn}\n{c64}")
        self.assertFalse(_has_insn(c64, "setp"))
        eq64 = _function_asm(asm, "fcmp_eq")
        for insn in ("ucomisd", "sete", "setne", "setnp", "setp"):
            self.assertTrue(_has_insn(eq64, insn), f"missing {insn}\n{eq64}")
        c32 = _function_asm(asm, "fcmp32")
        for insn in ("ucomiss", "setb", "setae", "setnp"):
            self.assertTrue(_has_insn(c32, insn), f"missing {insn}\n{c32}")
        eq32 = _function_asm(asm, "fcmp32eq")
        for insn in ("ucomiss", "sete", "setne", "setnp", "setp"):
            self.assertTrue(_has_insn(eq32, insn), f"missing {insn}\n{eq32}")
        for fn in ("nan_eq", "nan_ne", "nan_lt", "nan_le"):
            body = _function_asm(asm, fn)
            self.assertTrue(_has_insn(body, "divsd"), f"{fn} missing divsd\n{body}")
            self.assertTrue(_has_insn(body, "ucomisd"), f"{fn} missing ucomisd\n{body}")

    def test_float_casts_mixed_calls_and_register_classes(self):
        src = """
        (fn i_to_f64 [x i64] -> f64 (as x f64))
        (fn i_to_f32 [x i32] -> f32 (as x f32))
        (fn f_to_i [x f64] -> i64 (as x i64))
        (fn f32_to_i32 [x f32] -> i32 (as x i32))
        (fn f64_to_f32 [x f64] -> f32 (as x f32))
        (fn f32_to_f64 [x f32] -> f64 (as x f64))
        (fn u64_to_f64a [x u64] -> f64 (as x f64))
        (fn u64_to_f64b [x u64] -> f64 (as x f64))
        (fn u64_to_f32a [x u64] -> f32 (as x f32))
        (fn u64_to_f32b [x u64] -> f32 (as x f32))
        (fn mixed [a i64 b f64 c f32] -> f64
          (+ (as a f64) (+ b (as c f64))))
        (fn call_mixed [x i64] -> f64 (mixed x 2.5 (as 1.0 f32)))
        (extern "cardinal" host_fma [a f64 b f64 c f32] -> f64)
        (fn call_host_fma [x i64] -> f64
          (host_fma (as x f64) 2.5 (as 1.0 f32)))
        (fn eight [a f64 b f64 c f64 d f64 e f64 f f64 g f64 h f64] -> f64
          (+ a h))
        (fn call_eight [] -> f64
          (eight 1.0 2.0 3.0 4.0 5.0 6.0 7.0 8.0))
        (fn fourteen [a i64 b f64 c i64 d f64 e i64 f f64 g i64 h f64
                      i i64 j f64 k i64 l f64 m f64 n f64] -> f64
          (+ (as a f64) (+ b h)))
        (fn call_fourteen [] -> f64
          (fourteen 1 1.0 2 2.0 3 3.0 4 4.0 5 5.0 6 6.0 7.0 8.0))
        """
        asm = self._compile_ok(src)
        for fn, insn in (
            ("i_to_f64", "cvtsi2sdq"),
            ("i_to_f32", "cvtsi2ssq"),
            ("f_to_i", "cvttsd2siq"),
            ("f32_to_i32", "cvttss2siq"),
            ("f64_to_f32", "cvtsd2ss"),
            ("f32_to_f64", "cvtss2sd"),
        ):
            body = _function_asm(asm, fn)
            self.assertTrue(_has_insn(body, insn), f"{fn} missing {insn}\n{body}")
        u64f64 = _function_asm(asm, "u64_to_f64a")
        for insn in ("testq", "js", "cvtsi2sdq", "addsd", "andq", "shrq", "orq"):
            self.assertTrue(_has_insn(u64f64, insn), f"u64->f64 missing {insn}\n{u64f64}")
        u64f32 = _function_asm(asm, "u64_to_f32a")
        for insn in ("testq", "js", "cvtsi2ssq", "addss", "andq", "shrq", "orq"):
            self.assertTrue(_has_insn(u64f32, insn), f"u64->f32 missing {insn}\n{u64f32}")

        mixed = _function_asm(asm, "mixed")
        self.assertIn("movq %rdi, -8(%rbp)", mixed)
        self.assertIn("movsd %xmm0, -16(%rbp)", mixed)
        self.assertIn("movss %xmm1, -24(%rbp)", mixed)
        self.assertTrue(_has_insn(mixed, "cvtsi2sdq"))
        self.assertTrue(_has_insn(mixed, "cvtss2sd"))

        call_mixed = _function_asm(asm, "call_mixed")
        for fragment in (
            "popq %rdi",
            "popq %rax",
            "movq %rax, %xmm0",
            "movd %eax, %xmm1",
            "call mixed",
        ):
            self.assertIn(fragment, call_mixed)

        call_fma = _function_asm(asm, "call_host_fma")
        self.assertIn(".extern host_fma", asm)
        self.assertIn("call host_fma", call_fma)
        for fragment in ("movq %rax, %xmm0", "movq %rax, %xmm1", "movd %eax, %xmm2"):
            self.assertIn(fragment, call_fma)

        eight = _function_asm(asm, "eight")
        for reg in FLOAT_REGS:
            self.assertIn(f"movsd {reg}, -", eight)
        call_eight = _function_asm(asm, "call_eight")
        for reg in FLOAT_REGS:
            self.assertIn(f"movq %rax, {reg}", call_eight)
        self.assertIn("call eight", call_eight)

        fourteen = _function_asm(asm, "fourteen")
        self.assertIn("movq %rdi, -8(%rbp)", fourteen)
        self.assertIn("movq %r9, -88(%rbp)", fourteen)
        self.assertIn("movsd %xmm7, -112(%rbp)", fourteen)
        call_fourteen = _function_asm(asm, "call_fourteen")
        self.assertIn("popq %r9", call_fourteen)
        self.assertIn("movq %rax, %xmm7", call_fourteen)
        self.assertIn("call fourteen", call_fourteen)

    def test_f32_literal_overflow_matches_reference_inf(self):
        src = "(fn pos [] -> f32 1e40) (fn neg [] -> f32 -1e40)"
        prog = Program(src)
        self.assertTrue(math.isinf(prog.call("pos")))
        self.assertGreater(prog.call("pos"), 0)
        self.assertTrue(math.isinf(prog.call("neg")))
        self.assertLess(prog.call("neg"), 0)

        asm = self._compile_ok(src)
        pos_inf = struct.unpack("<I", struct.pack("<f", math.inf))[0]
        neg_inf = struct.unpack("<I", struct.pack("<f", -math.inf))[0]
        self.assertIn(f"movl ${pos_inf}, %eax", _function_asm(asm, "pos"))
        self.assertIn(f"movl ${neg_inf}, %eax", _function_asm(asm, "neg"))

    # ------------------------------------------------------------------
    # Errors
    # ------------------------------------------------------------------

    def test_unsupported_constructs_raise_compile_error(self):
        cases = [
            ("struct parameter", "(type P (struct [x i64])) (fn f [p P] -> i64 0)"),
            ("mutable parameter", "(fn f [(mut x i64)] -> void (set! x 1))"),
            (
                "struct constructor",
                "(type P (struct [x i64])) (fn f [] -> i64 (let [p (P 1)] 0))",
            ),
            (
                "struct field",
                "(type P (struct [x i64])) (fn f [] -> i64 (field (P 1) x))",
            ),
            ("enum parameter", "(type E (enum [A])) (fn f [e E] -> i64 0)"),
            ("match float", "(fn f [x f64] -> i64 (match x (_ 1)))"),
            ("match string", '(fn f [x str] -> i64 (match x (_ 1)))'),
            (
                "match enum",
                "(type E (enum [A] [B])) (fn f [] -> i64 (match (E.A) ((A) 1) ((B) 2)))",
            ),
            ("string return", '(fn f [] -> str "x")'),
            ("string let", '(fn f [] -> i64 (let [s "x"] 0))'),
            ("len builtin", '(fn f [] -> u64 (len "abc"))'),
            ("println builtin", "(fn f [] -> void (println 1))"),
            (
                "str-concat builtin",
                '(fn f [] -> i64 (let [s (str-concat "a" "b")] 0))',
            ),
            ("int->str builtin", "(fn f [] -> i64 (let [s (int->str 1)] 0))"),
            (
                "float->str builtin",
                "(fn f [] -> i64 (let [s (float->str 1.0)] 0))",
            ),
            (
                "bytes collection",
                "(fn f [] -> void (do (var b bytes (bytes-new 4)) (do)))",
            ),
            (
                "vec collection",
                "(fn f [] -> void (do (var v (vec i64) (vec-new i64)) (do)))",
            ),
            ("float modulo f64", "(fn f [a f64 b f64] -> f64 (% a b))"),
            ("float modulo f32", "(fn f [a f32 b f32] -> f32 (% a b))"),
            ("float modulo literal", "(fn f [] -> f64 (% 1.0 2.0))"),
        ]
        for label, src in cases:
            with self.subTest(label=label, src=src):
                with self.assertRaises(CompileError) as cm:
                    compile_source(src, "bad.cardl")
                self.assertIsInstance(cm.exception, CardinalError)
                self.assertIn("support", str(cm.exception).lower())

    def test_too_many_arguments_raise_compile_error(self):
        cases = [
            (
                "seven int params",
                "(fn f [a i64 b i64 c i64 d i64 e i64 f i64 g i64] -> i64 a)",
                "at most 6 integer parameters",
            ),
            (
                "nine float params",
                "(fn f [a f64 b f64 c f64 d f64 e f64 f f64 g f64 h f64 i f64] -> f64 a)",
                "at most 8 float parameters",
            ),
            (
                "seven int call args",
                '(extern "cardinal" h [a i64 b i64 c i64 d i64 e i64 f i64 g i64] -> i64) '
                "(fn f [] -> i64 (h 1 2 3 4 5 6 7))",
                "at most 6 integer call arguments",
            ),
            (
                "nine float call args",
                '(extern "cardinal" h [a f64 b f64 c f64 d f64 e f64 f f64 g f64 h f64 i f64] -> f64) '
                "(fn f [] -> f64 (h 1.0 2.0 3.0 4.0 5.0 6.0 7.0 8.0 9.0))",
                "at most 8 float call arguments",
            ),
            (
                "mixed seven int call args",
                '(extern "cardinal" h [a i64 b i64 c i64 d i64 e i64 f i64 g i64 '
                "h1 f64 h2 f64 h3 f64 h4 f64 h5 f64 h6 f64 h7 f64 h8 f64] -> i64) "
                "(fn f [] -> i64 (h 1 2 3 4 5 6 7 1.0 2.0 3.0 4.0 5.0 6.0 7.0 8.0))",
                "at most 6 integer call arguments",
            ),
            (
                "mixed nine float call args",
                '(extern "cardinal" h [a i64 b i64 c i64 d i64 e i64 f i64 '
                "g f64 h1 f64 h2 f64 h3 f64 h4 f64 h5 f64 h6 f64 h7 f64 h8 f64] -> f64) "
                "(fn f [] -> f64 (h 1 2 3 4 5 6 1.0 2.0 3.0 4.0 5.0 6.0 7.0 8.0 9.0))",
                "at most 8 float call arguments",
            ),
        ]
        for label, src, needle in cases:
            with self.subTest(label=label):
                with self.assertRaises(CompileError) as cm:
                    compile_source(src, "bad.cardl")
                self.assertIn(needle, str(cm.exception).lower())

    def test_invalid_source_raises_cardinal_error_cleanly(self):
        cases = [
            ("unterminated form", "(fn f [] -> i64 1", ParseError),
            ("unexpected close paren", "(fn f [] -> i64 1))", ParseError),
            ("type mismatch", "(fn f [] -> i64 (+ 1 true))", TypeError_),
            ("unknown variable", "(fn f [] -> i64 unknown)", TypeError_),
            ("unknown type", "(fn f [x Nope] -> i64 0)", TypeError_),
            ("duplicate function", "(fn f [] -> i64 1) (fn f [] -> i64 2)", TypeError_),
            ("macro rejected", "(macro m [] 1)", TypeError_),
            ("duplicate let binding", "(fn f [] -> i64 (let [x 1 x 2] x))", TypeError_),
            ("immutable set!", "(fn f [x i64] -> i64 (do (set! x 2) x))", TypeError_),
            ("break outside loop", "(fn f [] -> i64 (do (break) 0))", TypeError_),
            ("invalid cast", "(fn f [] -> i64 (as 1.0 bool))", TypeError_),
            ("integer out of range", "(fn f [] -> i8 300)", TypeError_),
            (
                "wrong arity",
                "(fn f [x i64] -> i64 x) (fn g [] -> i64 (f 1 2))",
                TypeError_,
            ),
        ]
        self.assertTrue(issubclass(CompileError, CardinalError))
        for label, src, exc in cases:
            with self.subTest(label=label, src=src):
                with self.assertRaises(exc) as cm:
                    compile_source(src, "bad.cardl")
                self.assertIsInstance(cm.exception, CardinalError)
                self.assertTrue(str(cm.exception))

    # ------------------------------------------------------------------
    # Optional clang assembly validation
    # ------------------------------------------------------------------

    def test_clang_assembly_validation(self):
        if shutil.which("clang") is None:
            self.skipTest("clang not available on PATH")
        modules = [
            """
            (extern "cardinal" host-add [a i64 b i64] -> i64)
            (fn add [a i64 b i64] -> i64 (+ a b))
            (fn six [a i64 b i64 c i64 d i64 e i64 f i64] -> i64
              (+ (+ a b) (+ (+ c d) (+ e f))))
            (fn fact [n i64] -> i64 (if (== n 0) 1 (* n (fact (- n 1)))))
            (fn loop [n i64] -> i64
              (do
                (var i i64 0)
                (var s i64 0)
                (while (< i n)
                  (set! i (+ i 1))
                  (if (== i 2) (continue) (do))
                  (if (> i 7) (break) (do))
                  (set! s (+ s i)))
                s))
            (fn cmp [a u32 b u32] -> bool (&& (< a b) (!= a b)))
            (fn bits [a u32 b u32] -> u32 (^ (| (& a b) (<< a b)) (>> a b)))
            (fn casts [x i64] -> i64
              (let [a (as x i8) b (as x u8) c (as x i16) d (as x u16)
                    e (as x i32) f (as x u32)]
                (+ (as a i64) (+ (as b i64) (+ (as c i64) (+ (as d i64) (+ (as e i64) (as f i64))))))))
            (fn is-even? [n i64] -> bool (== (% n 2) 0))
            (fn use [x i64] -> i64 (host-add (six 1 2 3 4 5 6) x))
            """,
            """
            (fn fadd [a f64 b f64] -> f64 (+ a b))
            (fn fsub [a f64 b f64] -> f64 (- a b))
            (fn fmul [a f64 b f64] -> f64 (* a b))
            (fn fdiv [a f64 b f64] -> f64 (/ a b))
            (fn fneg [a f64] -> f64 (- a))
            (fn fadd32 [a f32 b f32] -> f32 (+ a b))
            (fn fsub32 [a f32 b f32] -> f32 (- a b))
            (fn fmul32 [a f32 b f32] -> f32 (* a b))
            (fn fdiv32 [a f32 b f32] -> f32 (/ a b))
            (fn fneg32 [a f32] -> f32 (- a))
            (fn fcmp [a f64 b f64] -> bool
              (&& (&& (< a b) (<= a b)) (&& (> a b) (>= a b))))
            (fn fcmp_eq [a f64 b f64] -> bool (&& (== a b) (!= a b)))
            (fn fcmp32 [a f32 b f32] -> bool (&& (< a b) (>= a b)))
            (fn nan_cmp [x f64] -> bool (&& (== x (/ 0.0 0.0)) (!= x (/ 0.0 0.0))))
            (fn lit64 [] -> f64 -1.5)
            (fn lit32 [] -> f32 -1.5)
            (fn f32lit [x f32] -> f32 (+ x 1.5))
            (fn f64lit [x f64] -> f64 (+ 1.5 x))
            (fn early [x f64] -> f64 (do (if (< x 0.0) (return (- x)) (do)) x))
            (fn condf [x f64] -> f64 (cond ((< x 0.0) (- x)) (else x)))
            """,
            """
            (fn i_to_f64 [x i64] -> f64 (as x f64))
            (fn i_to_f32 [x i32] -> f32 (as x f32))
            (fn f_to_i [x f64] -> i64 (as x i64))
            (fn f32_to_i32 [x f32] -> i32 (as x i32))
            (fn f64_to_f32 [x f64] -> f32 (as x f32))
            (fn f32_to_f64 [x f32] -> f64 (as x f64))
            (fn u64_to_f64a [x u64] -> f64 (as x f64))
            (fn u64_to_f64b [x u64] -> f64 (as x f64))
            (fn u64_to_f32a [x u64] -> f32 (as x f32))
            (fn u64_to_f32b [x u64] -> f32 (as x f32))
            (fn mixed [a i64 b f64 c f32] -> f64
              (+ (as a f64) (+ b (as c f64))))
            (fn call_mixed [x i64] -> f64 (mixed x 2.5 (as 1.0 f32)))
            (extern "cardinal" host-fma [a f64 b f64 c f32] -> f64)
            (fn call_host_fma [x i64] -> f64
              (host-fma (as x f64) 2.5 (as 1.0 f32)))
            (fn eight [a f64 b f64 c f64 d f64 e f64 f f64 g f64 h f64] -> f64
              (+ a h))
            (fn call_eight [] -> f64
              (eight 1.0 2.0 3.0 4.0 5.0 6.0 7.0 8.0))
            (fn fourteen [a i64 b f64 c i64 d f64 e i64 f f64 g i64 h f64
                          i i64 j f64 k i64 l f64 m f64 n f64] -> f64
              (+ (as a f64) (+ b h)))
            (fn call_fourteen [] -> f64
              (fourteen 1 1.0 2 2.0 3 3.0 4 4.0 5 5.0 6 6.0 7.0 8.0))
            """,
        ]
        for i, src in enumerate(modules):
            with self.subTest(module=i):
                asm = self._compile_ok(src)
                self._assert_assembles_with_clang(asm)


if __name__ == "__main__":
    unittest.main()
