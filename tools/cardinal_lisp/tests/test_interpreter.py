import os
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
from interpreter import (  # noqa: E402
    Program,
    ParseError,
    TypeError_,
    RuntimeError_,
    format_value,
)
from compiler import Compiler, CompileError, compile_source  # noqa: E402


class CardinalLispTests(unittest.TestCase):
    def test_parser_comments_and_literals(self):
        src = r'''
        ; line comment
        #| block #| nested |# comment |#
        (module demo)
        (fn main [] -> i64
          (let [s "a\nb\x41"]
            (+ (as (len s) i64) 0x10)))
        '''
        prog = Program(src, "test.cardl")
        self.assertEqual(prog.module, "demo")
        self.assertEqual(prog.call("main"), 20)

    def test_floats_and_casts(self):
        src = '''
        (module float-test)
        (fn add [a f64 b f64] -> f64 (+ a b))
        (fn mul32 [x f32] -> f32 (* x 2.0))
        (fn mix [] -> f64 (let [x (as 1 f64)] (+ x 2.5)))
        (fn trunc [] -> i32 (as 3.9 i32))
        (fn tofloat [] -> f32 (as 2 f32))
        '''
        p = Program(src)
        self.assertAlmostEqual(p.call("add", [1.5, 2.25]), 3.75)
        self.assertEqual(p.call("mul32", [1.5]), 3.0)
        self.assertEqual(p.call("mix"), 3.5)
        self.assertEqual(p.call("trunc"), 3)
        self.assertEqual(p.call("tofloat"), 2.0)
        self.assertEqual(format_value(p.call("add", [1.0, 2.0])), "3.0")

    def test_int_widths_and_wrapping(self):
        src = '''
        (module int-test)
        (fn add8 [a i8 b i8] -> i8 (+ a b))
        (fn subu8 [a u8 b u8] -> u8 (- a b))
        (fn wrap [] -> u8 (as 300 u8))
        (fn neg [] -> i32 (as -2 i32))
        '''
        p = Program(src)
        self.assertEqual(p.call("add8", [127, 1]), -128)
        self.assertEqual(p.call("subu8", [0, 1]), 255)
        self.assertEqual(p.call("wrap"), 44)
        self.assertEqual(p.call("neg"), -2)

    def test_functions_recursion_and_control_flow(self):
        src = '''
        (module flow)
        (fn fact [n i64] -> i64
          (if (== n 0)
              1
              (* n (fact (- n 1)))))
        (fn sum-to [n i64] -> i64
          (do
            (var s i64 0)
            (var i i64 0)
            (while (<= i n)
              (set! s (+ s i))
              (set! i (+ i 1)))
            s))
        (fn early [x i64] -> i64
          (do
            (if (< x 0)
                (return 0)
                (do))
            (+ x 1)))
        (fn classify [x i64] -> i64
          (cond
            ((< x 0) -1)
            ((== x 0) 0)
            (else 1)))
        '''
        p = Program(src)
        self.assertEqual(p.call("fact", [5]), 120)
        self.assertEqual(p.call("sum-to", [10]), 55)
        self.assertEqual(p.call("early", [-5]), 0)
        self.assertEqual(p.call("early", [4]), 5)
        self.assertEqual(p.call("classify", [-2]), -1)
        self.assertEqual(p.call("classify", [0]), 0)
        self.assertEqual(p.call("classify", [2]), 1)

    def test_structs_enums_and_match(self):
        src = '''
        (module adt)
        (type Point (struct [x f64] [y f64]))
        (type Rect (struct [w f64] [h f64]))
        (type Shape (enum [Circle f64] [Box Rect] [Empty]))
        (fn dist2 [a Point b Point] -> f64
          (let [dx (- (field a x) (field b x))
                dy (- (field a y) (field b y))]
            (+ (* dx dx) (* dy dy))))
        (fn area [s Shape] -> f64
          (match s
            ((Circle r) (* 3.0 (* r r)))
            ((Box r) (* (field r w) (field r h)))
            ((Empty) 0.0)))
        (fn is-empty [s Shape] -> bool
          (match s
            ((Empty) true)
            (_ false)))
        '''
        p = Program(src)
        # Constructors are only valid inside checked expressions, so exercise
        # them through functions instead.
        src2 = src + '''
        (fn test-dist [] -> f64
          (dist2 (Point 1.0 2.0) (Point 4.0 6.0)))
        (fn test-circle [] -> f64 (area (Shape.Circle 2.0)))
        (fn test-box [] -> f64 (area (Shape.Box (Rect 3.0 4.0))))
        (fn test-empty [] -> f64 (area (Shape.Empty)))
        (fn test-is-empty [] -> bool (is-empty (Shape.Empty)))
        (fn test-not-empty [] -> bool (is-empty (Shape.Circle 1.0)))
        '''
        p = Program(src2)
        self.assertEqual(p.call("test-dist"), 25.0)
        self.assertEqual(p.call("test-circle"), 12.0)
        self.assertEqual(p.call("test-box"), 12.0)
        self.assertEqual(p.call("test-empty"), 0.0)
        self.assertTrue(p.call("test-is-empty"))
        self.assertFalse(p.call("test-not-empty"))

    def test_builtins_strings_bool_and_bitwise(self):
        src = '''
        (module builtins)
        (fn strtest [] -> str
          (str-concat "ab" "cd" (int->str 12) (float->str 1.5)))
        (fn bits [x u32] -> u32
          (| (<< x 2) (& 7 3)))
        (fn logic [a bool b bool] -> bool
          (&& (|| a b) (! b)))
        (fn eqtest [a i32 b i32] -> bool (== a b))
        '''
        p = Program(src)
        self.assertEqual(p.call("strtest"), "abcd121.5")
        self.assertEqual(p.call("bits", [1]), 7)
        self.assertTrue(p.call("logic", [True, False]))
        self.assertFalse(p.call("logic", [True, True]))
        self.assertTrue(p.call("eqtest", [4, 4]))

    def test_break_continue(self):
        src = """
        (module loops)
        (fn sum-odd [n i64] -> i64
          (do
            (var i i64 0)
            (var s i64 0)
            (while (< i n)
              (set! i (+ i 1))
              (if (== (% i 2) 0) (continue) (do))
              (if (> i 9) (break) (do))
              (set! s (+ s i)))
            s))
        """
        p = Program(src)
        self.assertEqual(p.call("sum-odd", [20]), 25)  # 1+3+5+7+9
        with self.assertRaises(TypeError_):
            Program("(fn f [] -> i64 (do (break) 0))")

    def test_vec_bytes_and_extern(self):
        src = """
        (module collections)
        (extern "cardinal" host-add [a i64 b i64] -> i64)
        (fn use-host [x i64] -> i64 (host-add x 5))
        (fn vec-sum [n u64] -> u64
          (do
            (var v (vec u64) (vec-new u64))
            (var i u64 0)
            (while (< i n)
              (vec-push! v i)
              (set! i (+ i 1)))
            (var s u64 0)
            (set! i 0)
            (while (< i (vec-len v))
              (set! s (+ s (vec-get v i)))
              (set! i (+ i 1)))
            s))
        (fn bytes-test [] -> str
          (do
            (var b bytes (bytes-from-str "Hi"))
            (bytes-push! b 33)
            (bytes-set! b 0 104)
            (bytes-to-str b)))
        (fn bytes-len-get [] -> u64
          (do
            (var b bytes (bytes-new 8))
            (bytes-push! b 65)
            (bytes-push! b 66)
            (+ (bytes-len b) (as (bytes-get b 1) u64))))
        (fn str-get-test [] -> u64 (as (str-get "AZ" 1) u64))
        """
        p = Program(src, host_functions={"host-add": lambda a, b: a + b})
        self.assertEqual(p.call("use-host", [4]), 9)
        self.assertEqual(p.call("vec-sum", [10]), 45)
        self.assertEqual(p.call("bytes-test"), "hi!")
        self.assertEqual(p.call("bytes-len-get"), 68)
        self.assertEqual(p.call("str-get-test"), 90)

        # Missing host binding and runtime bounds traps.
        p2 = Program(src)
        with self.assertRaises(RuntimeError_):
            p2.call("use-host", [1])
        with self.assertRaises(RuntimeError_):
            Program("(fn f [] -> u64 (do (var v (vec u64) (vec-new u64)) (vec-get v 0)))").call("f")
        with self.assertRaises(RuntimeError_):
            Program("(fn f [] -> u8 (do (var b bytes (bytes-new 0)) (bytes-get b 0)))").call("f")

        for bad, needle in [
            ("(fn f [] -> void (do (var v (vec u64) (vec-new u64)) (vec-push! v true)))", "expected u64"),
            ("(fn f [] -> u64 (vec-get (bytes-new 1) 0))", "requires a vector"),
            ("(fn f [] -> void (bytes-set! (bytes-new 1) 0 300))", "out of range"),
            ("(fn f [] -> i64 (host-add 1 2))", "unknown"),
        ]:
            with self.subTest(bad=bad):
                with self.assertRaises(TypeError_) as cm:
                    Program(bad)
                self.assertIn(needle, str(cm.exception).lower())

    def test_type_errors(self):
        cases = [
            ("(fn f [] -> i64 (+ 1 2.0))", "expected i64"),
            ("(fn f [] -> i32 1.0)", "expected i32"),
            ("(fn f [x i32] -> i32 (+ x 1.0))", "expected i32"),
            ("(fn f [] -> i64 (+ 1 true))", "expected i64"),
            ("(fn f [] -> i64 unknown)", "unknown variable"),
            ("(fn f [x i32] -> i32 x) (fn g [] -> i32 (f 1 2))", "expects 1 arguments"),
            ("(fn f [x i32] -> i32 (do (set! x 2) x))", "immutable"),
            ("(fn f [] -> i64 (if 1 2 3))", "expected bool"),
            ("(macro m [] 1)", "macros"),
            ("(type P (struct [x i64])) (fn f [p P] -> i64 (field p y))", "no field"),
            ("(type P (struct [x i64] [x i64]))", "duplicate field"),
            ("(fn f [] -> i8 300)", "out of range"),
            ("(fn f [] -> i32 (as 1.0 bool))", "cannot cast"),
        ]
        for src, needle in cases:
            with self.subTest(src=src):
                with self.assertRaises(TypeError_) as cm:
                    Program(src)
                self.assertIn(needle, str(cm.exception).lower())

    def test_compiler_integer_core(self):
        src = """
        (module compiled)
        (fn fact [n i64] -> i64
          (if (== n 0) 1 (* n (fact (- n 1)))))
        (fn add [a i64 b i64] -> i64 (+ a b))
        (fn sum-odd [n i64] -> i64
          (do
            (var i i64 0)
            (var s i64 0)
            (while (< i n)
              (set! i (+ i 1))
              (if (== (% i 2) 0) (continue) (do))
              (if (> i 9) (break) (do))
              (set! s (+ s i)))
            s))
        (fn main [] -> i64 (add (fact 5) (sum-odd 20)))
        """
        asm = compile_source(src, "compiled.cardl")
        self.assertIn(".globl fact", asm)
        self.assertIn("call fact", asm)
        self.assertIn("call add", asm)
        self.assertIn("idivq", asm)
        self.assertIn("imulq", asm)
        self.assertIn("sete", asm)
        self.assertIn("movsbq", asm) if "i8" in src else None
        self.assertIn("ret", asm)
        clang = shutil.which("clang")
        if clang is not None:
            with tempfile.TemporaryDirectory() as td:
                sp = os.path.join(td, "out.s")
                op = os.path.join(td, "out.o")
                with open(sp, "w", encoding="utf-8") as f:
                    f.write(asm)
                r = subprocess.run(
                    [clang, "--target=x86_64-elf", "-c", sp, "-o", op],
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertTrue(os.path.exists(op))

        with self.assertRaises(CompileError):
            compile_source("(fn f [] -> f64 (% 1.0 2.0))")
        with self.assertRaises(CompileError):
            compile_source("(type P (struct [x i64])) (fn f [] -> i64 (field (P 1) x))")

    def test_parse_and_runtime_errors(self):
        with self.assertRaises(ParseError):
            Program("(fn f [] -> i64 1")
        with self.assertRaises(RuntimeError_):
            Program("(fn f [] -> i64 (/ 1 0))").call("f")
        with self.assertRaises(RuntimeError_):
            Program("(type E (enum [A] [B])) (fn f [] -> i64 (match (E.A) ((B) 1)))").call("f")


if __name__ == "__main__":
    unittest.main()
