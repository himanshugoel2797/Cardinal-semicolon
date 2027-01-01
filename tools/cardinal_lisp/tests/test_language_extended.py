import contextlib
import io
import math
import os
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS_DIR = os.path.abspath(os.path.join(HERE, ".."))
INTERPRETER_PATH = os.path.join(TOOLS_DIR, "interpreter.py")
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from interpreter import (  # noqa: E402
    ParseError,
    Parser,
    Program,
    RuntimeError_,
    SList,
    SVector,
    Symbol,
    TypeError_,
    format_value,
)


def f32(value):
    return struct.unpack("<f", struct.pack("<f", value))[0]


def wrap_int(value, bits, signed):
    value &= (1 << bits) - 1
    if signed and value >= (1 << (bits - 1)):
        value -= 1 << bits
    return value


def assert_type_error(testcase, src, needle=None):
    with testcase.assertRaises(TypeError_) as cm:
        Program(src, "test.cardl")
    if needle is not None:
        testcase.assertIn(needle.lower(), str(cm.exception).lower())
    return cm.exception


class ParserLexerTests(unittest.TestCase):
    def test_line_and_nested_block_comments(self):
        src = """
        ; leading line comment
        #| outer #| nested |# still outer |#
        (module comments)
        (fn main [] -> i64 ; trailing comment
          1) ; comment at EOF without newline"""
        prog = Program(src, "comments.cardl")
        self.assertEqual(prog.module, "comments")
        self.assertEqual(prog.call("main"), 1)

        forms = Parser('"a ; b #| c |#" ; real comment', "s.cardl").parse_all()
        self.assertEqual(forms, ["a ; b #| c |#"])
        self.assertEqual(Parser("; only a comment\n#| block |#", "empty.cardl").parse_all(), [])

    def test_string_escapes(self):
        forms = Parser(r'"a\nb\tc\rd\0e\\f\"g\x41"', "s.cardl").parse_all()
        self.assertEqual(forms, ["a\nb\tc\rd\0e\\f\"gA"])
        # Literal newlines are allowed inside strings.
        self.assertEqual(Parser('"a\nb"').parse_all(), ["a\nb"])
        self.assertEqual(Parser('""').parse_all(), [""])

    def test_string_errors(self):
        bad_sources = [
            '"unterminated',
            r'"bad \q escape"',
            r'"bad \xG1 escape"',
            r'"bad \x4"',
            '"trailing backslash\\',
            r'"\x"',
        ]
        for src in bad_sources:
            with self.subTest(src=src):
                with self.assertRaises(ParseError):
                    Parser(src, "bad.cardl").parse_all()

    def test_number_literals_and_symbols(self):
        src = "1 -42 +7 0x1f 0X2A 1.5 .5 2. 1e3 -2.5e-2 true false + - foo"
        forms = Parser(src, "nums.cardl").parse_all()
        self.assertEqual(forms[0], 1)
        self.assertEqual(forms[1], -42)
        self.assertEqual(forms[2], 7)
        self.assertEqual(forms[3], 0x1F)
        self.assertEqual(forms[4], 0x2A)
        self.assertEqual(forms[5], 1.5)
        self.assertEqual(forms[6], 0.5)
        self.assertEqual(forms[7], 2.0)
        self.assertEqual(forms[8], 1000.0)
        self.assertAlmostEqual(forms[9], -0.025)
        self.assertIs(forms[10], True)
        self.assertIs(forms[11], False)
        self.assertIsInstance(forms[12], Symbol)
        self.assertEqual(forms[12], "+")
        self.assertIsInstance(forms[13], Symbol)
        self.assertEqual(forms[13], "-")
        self.assertEqual(forms[14], "foo")
        for idx in (0, 1, 2, 3, 4):
            self.assertIsInstance(forms[idx], int)
            self.assertNotIsInstance(forms[idx], bool)
        for idx in (5, 6, 7, 8, 9):
            self.assertIsInstance(forms[idx], float)

    def test_vectors_and_syntax_positions(self):
        forms = Parser("(f [a i64] [] [1 [2 3]] ())", "vec.cardl").parse_all()
        self.assertIsInstance(forms[0], SList)
        self.assertIsInstance(forms[0][1], SVector)
        self.assertIsInstance(forms[0][2], SVector)
        self.assertEqual(len(forms[0][2]), 0)
        self.assertIsInstance(forms[0][3], SVector)
        self.assertIsInstance(forms[0][3][1], SVector)
        self.assertIsInstance(forms[0][4], SList)
        self.assertEqual(forms[0][4], [])

        src = """
        (type P (struct [x i64]))
        (type E (enum [A] [B i64]))
        (fn f [p P] -> i64
          (let [v [1 2]]
            (+ (field p x) (len "ab"))))
        """
        # Binding vectors in let are accepted only as [name expr] pairs.
        with self.assertRaises(TypeError_):
            Program(src)
        # Vectors are not expressions.
        assert_type_error(self, "(fn f [] -> i64 [1 2])", "vectors are only valid")
        assert_type_error(self, "[1 2]", "top-level form")

    def test_malformed_delimiters_and_eof(self):
        bad_sources = [
            "(",
            "[",
            "(]",
            "[)",
            ")",
            "]",
            "(a (b)",
            "(a [b)]",
            "(a))",
            "#| unterminated",
            "#| a #| b |#",
            "(a #| unterminated",
            "(fn f [] -> i64 1",
        ]
        for src in bad_sources:
            with self.subTest(src=src):
                with self.assertRaises(ParseError):
                    Parser(src, "bad.cardl").parse_all()

    def test_parse_error_locations(self):
        with self.assertRaises(ParseError) as cm:
            Parser("\n)", "loc.cardl").parse_all()
        err = cm.exception
        self.assertEqual((err.line, err.col), (2, 1))
        self.assertIn("loc.cardl", str(err))
        self.assertIn("line 2", str(err))

        with self.assertRaises(ParseError) as cm:
            Parser("(fn f [] -> i64\n  (", "loc2.cardl").parse_all()
        self.assertEqual(cm.exception.line, 2)
        self.assertGreaterEqual(cm.exception.col, 1)

    def test_parse_all_forms_and_empty_program(self):
        self.assertEqual(Parser("", "empty.cardl").parse_all(), [])
        prog = Program("", "empty.cardl")
        self.assertIsNone(prog.module)
        self.assertEqual(prog.functions, {})


class StaticTypingTests(unittest.TestCase):
    def test_literal_contextual_typing(self):
        src = """
        (module ctx)
        (type P (struct [x f32] [y u8]))
        (type E (enum [V u16] [U]))
        (fn f-u8 [] -> u8 255)
        (fn f-i8 [] -> i8 -128)
        (fn f-u16 [] -> u16 65535)
        (fn f-u32 [] -> u32 4294967295)
        (fn f-u64 [] -> u64 18446744073709551615)
        (fn f-i64 [] -> i64 -9223372036854775808)
        (fn f-f32 [] -> f32 0.1)
        (fn f-f64 [] -> f64 0.1)
        (fn f-struct [] -> P (P 1.5 7))
        (fn f-enum [] -> E (E.V 42))
        (fn f-vec [] -> (vec u8)
          (let [v (vec-new u8)]
            (do (vec-push! v 255) v)))
        (fn f-bytes [] -> bytes
          (let [b (bytes-new 2)]
            (do (bytes-push! b 255) b)))
        (fn f-if [c bool] -> u8 (if c 1 2))
        (fn f-cond [c bool] -> u8 (cond (c 1) (else 2)))
        (fn f-match [x u8] -> u8 (match x (1 10) (_ 20)))
        (fn f-var [] -> u8 (do (var x u8 200) x))
        """
        p = Program(src, "ctx.cardl")
        self.assertEqual(p.call("f-u8"), 255)
        self.assertEqual(p.call("f-i8"), -128)
        self.assertEqual(p.call("f-u16"), 65535)
        self.assertEqual(p.call("f-u32"), 4294967295)
        self.assertEqual(p.call("f-u64"), 18446744073709551615)
        self.assertEqual(p.call("f-i64"), -9223372036854775808)
        self.assertEqual(p.call("f-f32"), f32(0.1))
        self.assertEqual(p.call("f-f64"), 0.1)
        struct_val = p.call("f-struct")
        self.assertEqual(struct_val.fields["x"], f32(1.5))
        self.assertEqual(struct_val.fields["y"], 7)
        enum_val = p.call("f-enum")
        self.assertEqual(enum_val.variant, "V")
        self.assertEqual(enum_val.payload, 42)
        vec_val = p.call("f-vec")
        self.assertEqual(vec_val.items, [255])
        bytes_val = p.call("f-bytes")
        self.assertEqual(list(bytes_val), [255])
        self.assertEqual(p.call("f-if", [True]), 1)
        self.assertEqual(p.call("f-if", [False]), 2)
        self.assertEqual(p.call("f-cond", [True]), 1)
        self.assertEqual(p.call("f-cond", [False]), 2)
        self.assertEqual(p.call("f-match", [1]), 10)
        self.assertEqual(p.call("f-match", [255]), 20)
        self.assertEqual(p.call("f-var"), 200)

    def test_strict_no_implicit_conversions(self):
        cases = [
            ("(fn f [a i32] -> i64 a)", "expected i64"),
            ("(fn f [a i32] -> i32 (+ a 1.0))", "expected i32"),
            ("(fn f [a i32 b i64] -> i64 (+ a b))", "expected i64"),
            ("(fn f [a i32 b f64] -> bool (== a b))", "expected i32"),
            ("(fn f [a i32] -> i32 (+ a (as 1 i64)))", "expected i32"),
            ("(fn f [] -> f64 1)", "expected f64"),
            ("(fn f [] -> i64 1.0)", "expected i64"),
            ("(fn f [] -> bool (== 1 1.0))", "expected i64"),
            ("(fn f [] -> i32 (let [x 1] x))", "expected i32"),
            ("(fn f [x i32] -> i64 (+ x 1))", "expected i64"),
            ("(fn f [x u8] -> i8 x)", "expected i8"),
            ("(fn f [x i32] -> bool (&& x true))", "expected bool"),
            ("(fn g [a i32] -> i32 a) (fn f [a i32] -> i64 (g a))", "expected i64"),
        ]
        for src, needle in cases:
            with self.subTest(src=src):
                assert_type_error(self, src, needle)

    def test_integer_literal_range_errors(self):
        cases = [
            ("(fn f [] -> i8 128)", "out of range"),
            ("(fn f [] -> i8 -129)", "out of range"),
            ("(fn f [] -> u8 256)", "out of range"),
            ("(fn f [] -> u8 -1)", "out of range"),
            ("(fn f [] -> i16 32768)", "out of range"),
            ("(fn f [] -> u16 -1)", "out of range"),
            ("(fn f [] -> i32 2147483648)", "out of range"),
            ("(fn f [] -> u32 4294967296)", "out of range"),
            ("(fn f [] -> i64 9223372036854775808)", "out of range"),
            ("(fn f [] -> u64 18446744073709551616)", "out of range"),
            ("(fn f [] -> u64 -1)", "out of range"),
            ("(fn f [] -> void (println 9223372036854775808))", "out of range"),
        ]
        for src, needle in cases:
            with self.subTest(src=src):
                assert_type_error(self, src, needle)

    def test_fixed_width_wrapping_all_int_types(self):
        specs = [
            ("i8", 8, True),
            ("i16", 16, True),
            ("i32", 32, True),
            ("i64", 64, True),
            ("u8", 8, False),
            ("u16", 16, False),
            ("u32", 32, False),
            ("u64", 64, False),
            ("usize", 64, False),
        ]
        parts = ["(module wrap)"]
        for name, bits, signed in specs:
            hi = (1 << (bits - 1)) - 1 if signed else (1 << bits) - 1
            lo = -(1 << (bits - 1)) if signed else 0
            parts.append(f"(fn {name}-add [x {name}] -> {name} (+ x 1))")
            parts.append(f"(fn {name}-sub [x {name}] -> {name} (- x 1))")
            parts.append(f"(fn {name}-neg [x {name}] -> {name} (- x))")
            parts.append(f"(fn {name}-mul [x {name}] -> {name} (* x 2))")
            parts.append(f"(fn {name}-cast [] -> {name} (as 300 {name}))")
            parts.append(f"(fn {name}-max [] -> {name} {hi})")
            parts.append(f"(fn {name}-min [] -> {name} {lo})")
        p = Program("\n".join(parts), "wrap.cardl")
        for name, bits, signed in specs:
            hi = (1 << (bits - 1)) - 1 if signed else (1 << bits) - 1
            lo = -(1 << (bits - 1)) if signed else 0
            with self.subTest(ty=name):
                self.assertEqual(p.call(f"{name}-add", [hi]), wrap_int(hi + 1, bits, signed))
                self.assertEqual(p.call(f"{name}-add", [hi]), lo)
                self.assertEqual(p.call(f"{name}-sub", [lo]), wrap_int(lo - 1, bits, signed))
                self.assertEqual(p.call(f"{name}-sub", [lo]), hi)
                self.assertEqual(p.call(f"{name}-neg", [lo]), wrap_int(-lo, bits, signed))
                self.assertEqual(p.call(f"{name}-neg", [hi]), wrap_int(-hi, bits, signed))
                self.assertEqual(p.call(f"{name}-mul", [hi]), wrap_int(hi * 2, bits, signed))
                self.assertEqual(p.call(f"{name}-cast"), wrap_int(300, bits, signed))
                self.assertEqual(p.call(f"{name}-max"), hi)
                self.assertEqual(p.call(f"{name}-min"), lo)

    def test_explicit_casts_and_nonfinite_trap(self):
        src = """
        (fn u8-wrap [] -> u8 (as 300 u8))
        (fn u8-neg [] -> u8 (as -1 u8))
        (fn i8-wrap [] -> i8 (as 255 i8))
        (fn u16-neg [] -> u16 (as -1 u16))
        (fn i32-trunc [] -> i32 (as 3.9 i32))
        (fn i32-neg-trunc [] -> i32 (as -3.9 i32))
        (fn u64-to-i64 [x u64] -> i64 (as x i64))
        (fn i64-to-u64 [x i64] -> u64 (as x u64))
        (fn i32-to-u64 [x i32] -> u64 (as x u64))
        (fn i64-to-i32 [x i64] -> i32 (as x i32))
        (fn f64-to-i32 [x f64] -> i32 (as x i32))
        (fn i32-to-f64 [x i32] -> f64 (as x f64))
        (fn i32-to-f32 [x i32] -> f32 (as x f32))
        (fn nonfinite [] -> i32 (as (as 1e40 f32) i32))
        """
        p = Program(src, "casts.cardl")
        self.assertEqual(p.call("u8-wrap"), 44)
        self.assertEqual(p.call("u8-neg"), 255)
        self.assertEqual(p.call("i8-wrap"), -1)
        self.assertEqual(p.call("u16-neg"), 65535)
        self.assertEqual(p.call("i32-trunc"), 3)
        self.assertEqual(p.call("i32-neg-trunc"), -3)
        self.assertEqual(p.call("u64-to-i64", [2**64 - 1]), -1)
        self.assertEqual(p.call("i64-to-u64", [-1]), 2**64 - 1)
        self.assertEqual(p.call("i32-to-u64", [-1]), 2**64 - 1)
        self.assertEqual(p.call("i64-to-i32", [2**32 + 5]), 5)
        self.assertEqual(p.call("i64-to-i32", [-(2**31) - 1]), 2**31 - 1)
        self.assertEqual(p.call("f64-to-i32", [3.9]), 3)
        self.assertEqual(p.call("f64-to-i32", [-3.9]), -3)
        self.assertEqual(p.call("i32-to-f64", [7]), 7.0)
        self.assertEqual(p.call("i32-to-f32", [16777217]), f32(16777216))
        with self.assertRaises(RuntimeError_):
            p.call("nonfinite")

    def test_float_rounding_f32_vs_f64(self):
        src = """
        (fn add32 [] -> f32 (+ 16777216.0 1.0))
        (fn add64 [] -> f64 (+ 16777216.0 1.0))
        (fn mul32 [] -> f32 (* 1.1 1.1))
        (fn div32 [] -> f32 (/ 1.0 3.0))
        (fn lit32 [] -> f32 0.1)
        (fn cast32 [] -> f32 (as 0.1 f32))
        (fn lit64 [] -> f64 0.1)
        (fn from-int32 [] -> f32 (as (as 16777217 i32) f32))
        (fn inf32 [] -> f32 (as 1e40 f32))
        (fn add32-vars [a f32 b f32] -> f32 (+ a b))
        """
        p = Program(src, "floats.cardl")
        self.assertEqual(p.call("add32"), 16777216.0)
        self.assertEqual(p.call("add64"), 16777217.0)
        a32 = f32(1.1)
        self.assertEqual(p.call("mul32"), f32(a32 * a32))
        self.assertEqual(p.call("div32"), f32(1.0 / 3.0))
        self.assertEqual(p.call("lit32"), f32(0.1))
        self.assertEqual(p.call("cast32"), f32(0.1))
        self.assertEqual(p.call("lit64"), 0.1)
        self.assertNotEqual(f32(0.1), 0.1)
        self.assertEqual(p.call("from-int32"), f32(16777216))
        self.assertTrue(math.isinf(p.call("inf32")))
        self.assertEqual(p.call("add32-vars", [f32(0.1), f32(0.2)]), f32(f32(0.1) + f32(0.2)))

    def test_if_cond_match_branch_type_agreement(self):
        cases = [
            ("(fn f [c bool] -> i64 (if c 1 true))", None),
            ("(fn f [] -> i64 (if true 1))", None),
            ("(fn f [] -> void (if true 1 (do)))", None),
            ("(fn f [] -> i64 (if 1 2 3))", "expected bool"),
            ("(fn f [c bool] -> i64 (cond (c 1) (else true)))", None),
            ("(fn f [c bool] -> i64 (cond (c 1)))", "requires an (else"),
            ("(fn f [c bool] -> i64 (cond c 1))", "clause must be"),
            ("(fn f [c bool] -> i64 (cond (c) 1))", "clause must be"),
            ("(type E (enum [A] [B])) (fn f [e E] -> i64 (match e ((A) 1) ((B) true)))", None),
            ("(type E (enum [A] [B])) (fn f [e E] -> i64 (match e))", "match"),
            ("(type E (enum [A] [B])) (fn f [e E] -> i64 (match e ((A))))", "clause must be"),
            ("(fn f [x i64] -> i64 (match x (_)))", "clause must be"),
            ("(fn f [x i64] -> i64 (match x (_ 1) (0 true)))", None),
        ]
        for src, needle in cases:
            with self.subTest(src=src):
                assert_type_error(self, src, needle)

        p = Program("""
        (fn ok-void [c bool] -> void (if c (do) (do)))
        (fn ok-void2 [c bool] -> void (if c (do)))
        (fn ok-cond [c bool] -> i64 (cond (c 1) (else 2)))
        """, "ok.cardl")
        self.assertIsNone(p.call("ok-void", [True]))
        self.assertIsNone(p.call("ok-void2", [True]))
        self.assertEqual(p.call("ok-cond", [True]), 1)

    def test_function_arity_type_and_return_checks(self):
        cases = [
            ("(fn f [a i32 b i32] -> i32 (+ a b)) (fn g [] -> i32 (f 1))", "expects 2 arguments"),
            ("(fn f [a i32 b i32] -> i32 (+ a b)) (fn g [] -> i32 (f 1 2 3))", "expects 2 arguments"),
            ("(fn f [a i32] -> i32 a) (fn g [] -> i32 (f 1.0))", "expected i32"),
            ("(fn f [] -> i64 true)", "expected i64"),
            ("(fn f [] -> i64 (do))", "returns void"),
            ("(fn f [] -> i64 (do (return true) 0))", "expected i64"),
            ("(fn f [] -> void (return 1))", "expected void"),
            ("(fn f [] -> void 1)", "expected void"),
            ("(fn f [] -> i64)", "body cannot be empty"),
            ("(fn f [x i32] -> i32 (f x))", None),
            ("(fn f [] -> i64 (do (return 1) 2))", None),
        ]
        for src, needle in cases:
            with self.subTest(src=src):
                if needle is None:
                    Program(src, "ok.cardl")
                else:
                    assert_type_error(self, src, needle)

        malformed = [
            "(fn)",
            "(fn f i64 -> i64 1)",
            "(fn f [a] -> i64 1)",
            "(fn f [a i64 a i64] -> i64 a)",
            "(fn f [1 i64] -> i64 1)",
            "(fn f [] i64 1)",
            "(fn f [] ->)",
            "(fn f [x i32] -> i32 (f 1 2))",
        ]
        for src in malformed:
            with self.subTest(src=src):
                with self.assertRaises(TypeError_):
                    Program(src, "bad.cardl")

        p = Program("(fn f [x i64] -> i64 x)", "call.cardl")
        with self.assertRaises(RuntimeError_):
            p.call("f", [])
        with self.assertRaises(RuntimeError_):
            p.call("f", [1, 2])
        with self.assertRaises(RuntimeError_):
            p.call("nope", [])

    def test_var_set_mutability_and_scoping(self):
        cases = [
            ("(fn f [x i32] -> i32 (do (set! x 2) x))", "immutable"),
            ("(fn f [] -> i64 (let [x 1] (do (set! x 2) x)))", "immutable"),
            ("(fn f [] -> i64 (do (set! y 1) 0))", "unknown variable"),
            ("(fn f [] -> i64 (do (var x i64 1) (set! x true) x))", "expected i64"),
            ("(fn f [] -> i64 (do (var x i64 1) (var x i64 2) x))", "duplicate"),
            ("(fn f [] -> i64 (do (var x 1) x))", "var"),
            ("(fn f [] -> i64 (let [x 1 x 2] x))", "duplicate"),
            ("(fn f [] -> i64 (do (var x i64 x) x))", "unknown variable"),
            ("(fn f [] -> i64 (do (do (var x i64 1)) x))", "unknown variable"),
            ("(fn f [] -> i64 (let [x x] x))", "unknown variable"),
        ]
        for src, needle in cases:
            with self.subTest(src=src):
                assert_type_error(self, src, needle)

        src = """
        (fn shadow-let [x i64] -> i64
          (let [x (+ x 1) y x]
            (+ x y)))
        (fn shadow-var [] -> i64
          (do
            (var x i64 1)
            (do
              (var x i64 2)
              (set! x (+ x 10)))
            x))
        (fn shadow-param [x i64] -> i64
          (do (var x i64 (+ x 1))
              (set! x (* x 2))
              x))
        (fn multi-body [] -> i64
          (let [x 1] (+ x 1) (+ x 2)))
        (fn empty-let [] -> i64 (let [] 42))
        """
        p = Program(src, "scope.cardl")
        self.assertEqual(p.call("shadow-let", [5]), 12)
        self.assertEqual(p.call("shadow-var"), 1)
        self.assertEqual(p.call("shadow-param", [5]), 12)
        self.assertEqual(p.call("multi-body"), 3)
        self.assertEqual(p.call("empty-let"), 42)

    def test_duplicate_declarations_and_type_declarations(self):
        cases = [
            ("(type P (struct [x i64])) (type P (struct [y i64]))", "duplicate"),
            ("(type i64 (struct [x i64]))", "reserved"),
            ("(type P (struct [x i64] [x i64]))", "duplicate field"),
            ("(type E (enum [A] [A]))", "duplicate variant"),
            ("(fn f [x i64 x i64] -> i64 x)", "duplicate parameter"),
            ("(extern \"m\" f [a i32 a i32] -> i32)", "duplicate"),
            ("(fn f [] -> i64 1) (fn f [] -> i64 2)", "duplicate"),
            ("(extern \"m\" f [] -> i64) (fn f [] -> i64 1)", "duplicate"),
            ("(extern \"m\" f [] -> i64) (extern \"n\" f [] -> i64)", "duplicate"),
            ("(type P (structx))", "type body"),
            ("(type P 1)", "type body"),
            ("(type P (struct [x]))", "struct field"),
            ("(type P (struct x))", "struct field"),
            ("(type E (enum [1]))", "enum variant"),
            ("(type E (enum [A i64 extra]))", "enum variant"),
            ("(type E (enum [A 1]))", "invalid type"),
            ("(type P (struct))", None),
        ]
        for src, needle in cases:
            with self.subTest(src=src):
                if needle is None:
                    Program(src, "ok.cardl")
                else:
                    assert_type_error(self, src, needle)

        p = Program("(type P (struct)) (fn f [] -> P (P))", "empty.cardl")
        self.assertEqual(format_value(p.call("f")), "P()")

    def test_unknown_types_fields_variants_and_macros(self):
        cases = [
            ("(fn f [x nope] -> i64 0)", "unknown type"),
            ("(fn f [] -> nope 0)", "unknown type"),
            ("(fn f [] -> i64 (do (var x nope 0) 0))", "unknown type"),
            ("(type P (struct [x nope]))", "unknown type"),
            ("(type E (enum [A nope]))", "unknown type"),
            ("(type P (struct [x (vec nope)]))", "unknown type"),
            ("(fn f [] -> (vec nope) (vec-new nope))", "unknown type"),
            ("(fn f [] -> i64 (as 1 nope))", "unknown type"),
            ("(type P (struct [x i64])) (fn f [p P] -> i64 (field p y))", "no field"),
            ("(fn f [x i64] -> i64 (field x y))", "requires a struct"),
            ("(type E (enum [A])) (fn f [] -> i64 (E.B))", "no variant"),
            ("(type E (enum [A])) (fn f [e E] -> i64 (match e ((B) 1) (_ 2)))", "no variant"),
            ("(type E (enum [A])) (fn f [] -> i64 (E.A 1))", "takes no payload"),
            ("(type E (enum [A i64])) (fn f [] -> i64 (E.A))", "expects 1 payload"),
            ("(type P (struct [x i64])) (fn f [] -> i64 (P 1 2))", "expects 1 fields"),
            ("(type P (struct [x i64])) (fn f [] -> i64 (P true))", "expected i64"),
            ("(macro m [] 1)", "macros"),
            ("(fn f [] -> i64 (macro m [] 1))", "unknown form"),
            ("(fn f [] -> i64 null)", "null is not supported"),
            ("(fn f [] -> i64 (+ 1 missing))", "unknown variable"),
            ("(fn f [] -> i64 (unknown-fn 1))", "unknown form or function"),
            ("(fn f [] -> (vec u8) (vec-new u16))", "expected (vec u8)"),
        ]
        for src, needle in cases:
            with self.subTest(src=src):
                assert_type_error(self, src, needle)

        # Valid recursive type references are allowed.
        Program("(type Node (struct [next Node] [value i64]))", "rec.cardl")

    def test_unknown_extern_and_top_level_forms(self):
        cases = [
            ("(module)", "module"),
            ("(module 1)", "module"),
            ("(module a b)", "module"),
            ("(import 1)", "import"),
            ("(export \"x\")", "export"),
            ("(extern m f [] -> i64)", "extern"),
            ("(extern \"m\" \"f\" [] -> i64)", "extern name"),
            ("(extern \"m\" f [a] -> i64)", "extern parameters"),
            ("(extern \"m\" f [1 i32] -> i64)", "extern parameter"),
            ("(extern \"m\" f [a i32 a i64] -> i64)", "duplicate extern parameter"),
            ("(extern \"m\" f [a i32] ->)", "extern"),
            ("(extern \"m\" f [] -> i64 extra)", "extern"),
            ("42", "top-level form"),
            ("()", "top-level form"),
            ("((fn f [] -> i64 1))", "top-level form"),
            ("(let [x 1] x)", "unsupported top-level form"),
            ("(foo 1)", "unsupported top-level form"),
            ("(return 1)", "unsupported top-level form"),
            ("(break)", "unsupported top-level form"),
        ]
        for src, needle in cases:
            with self.subTest(src=src):
                assert_type_error(self, src, needle)

    def test_bitwise_typing(self):
        cases = [
            ("(fn f [a u8 b u16] -> u8 (& a b))", "expected u8"),
            ("(fn f [a f64 b f64] -> f64 (& a b))", "integer operands"),
            ("(fn f [a bool] -> bool (& a a))", "integer operands"),
            ("(fn f [a u8] -> u8 (<< a 1.0))", "expected u8"),
            ("(fn f [a u8] -> u8 (>> a (as 1 u16)))", "expected u8"),
            ("(fn f [a u8] -> u8 (& a))", "expects 2 arguments"),
            ("(fn f [a u8] -> u8 (<< a 1 2))", "expects 2 arguments"),
        ]
        for src, needle in cases:
            with self.subTest(src=src):
                assert_type_error(self, src, needle)

    def test_equality_and_comparison_typing(self):
        valid = """
        (type P (struct [x i64]))
        (type E (enum [A]))
        (fn cmp [a i32 b i32] -> bool (< a b))
        (fn streq [a str b str] -> bool (== a b))
        (fn bool_eq [a bool b bool] -> bool (== a b))
        (fn struct_eq [a P b P] -> bool (== a b))
        (fn enum_eq [a E b E] -> bool (== a b))
        (fn lit_cmp [a u8] -> bool (== a 1))
        """
        Program(valid, "eq.cardl")
        cases = [
            ("(fn f [a i32 b i64] -> bool (< a b))", "expected i32"),
            ("(fn f [a str b str] -> bool (< a b))", "numeric"),
            ("(fn f [a bytes b bytes] -> bool (== a b))", "not supported"),
            ("(fn f [a (vec u8) b (vec u8)] -> bool (== a b))", "not supported"),
            ("(fn f [] -> bool (== 1 true))", "matching operand types"),
            ("(fn f [a i64] -> bool (== a true))", "expected i64"),
            ("(fn f [a i64] -> bool (< a true))", "expected i64"),
            ("(fn f [a bool] -> bool (< a false))", "numeric"),
        ]
        for src, needle in cases:
            with self.subTest(src=src):
                assert_type_error(self, src, needle)

    def test_loop_control_typing_and_match_patterns(self):
        cases = [
            ("(fn f [] -> void (break))", "outside loop"),
            ("(fn f [] -> void (continue))", "outside loop"),
            ("(fn f [c bool] -> void (if c (break) (do)))", "outside loop"),
            ("(fn f [] -> void (while 1 (do)))", "expected bool"),
            ("(fn f [] -> void (while true (do)) (break))", "outside loop"),
            ("(fn f [x i64] -> i64 (match x (true 1) (_ 2)))", "bool pattern"),
            ("(fn f [x bool] -> i64 (match x (1 1) (_ 2)))", "integer pattern"),
            ("(fn f [x str] -> i64 (match x (1 1) (_ 2)))", "integer pattern"),
            ("(fn f [x i64] -> i64 (match x (\"s\" 1) (_ 2)))", "string pattern"),
            ("(fn f [x i64] -> i64 (match x ((A) 1) (_ 2)))", "enum variant pattern"),
            ("(type E (enum [A])) (fn f [e E] -> i64 (match e ((A 1) 1) (_ 2)))", "no payload"),
            ("(type E (enum [A i64])) (fn f [e E] -> i64 (match e ((A) 1) (_ 2)))", "expects 1 pattern"),
            ("(fn f [x i64] -> i64 (match x ([1] 1) (_ 2)))", "unsupported match pattern"),
            ("(fn f [x i64] -> i64 (match x ((1) 1) (_ 2)))", "unsupported match pattern"),
            ("(fn f [x i64] -> i64 (match x (y (do (set! y 2) y))))", "immutable"),
            ("(fn f [x i64] -> i64 (match x (_ _)))", "unknown variable"),
        ]
        for src, needle in cases:
            with self.subTest(src=src):
                assert_type_error(self, src, needle)

class RuntimeTests(unittest.TestCase):
    def test_recursion_and_mutual_recursion(self):
        src = """
        (module rec)
        (fn fact [n i64] -> i64
          (if (== n 0) 1 (* n (fact (- n 1)))))
        (fn fib [n i64] -> i64
          (if (<= n 1) n (+ (fib (- n 1)) (fib (- n 2)))))
        (fn is-even [n i64] -> bool
          (if (== n 0) true (is-odd (- n 1))))
        (fn is-odd [n i64] -> bool
          (if (== n 0) false (is-even (- n 1))))
        """
        p = Program(src, "rec.cardl")
        self.assertEqual(p.call("fact", [0]), 1)
        self.assertEqual(p.call("fact", [1]), 1)
        self.assertEqual(p.call("fact", [10]), 3628800)
        self.assertEqual(p.call("fib", [10]), 55)
        self.assertTrue(p.call("is-even", [10]))
        self.assertFalse(p.call("is-even", [7]))
        self.assertTrue(p.call("is-odd", [7]))

    def test_loops_break_continue_and_early_return(self):
        src = """
        (module flow)
        (fn nested-loops [] -> i64
          (do
            (var total i64 0)
            (var i i64 0)
            (while (< i 5)
              (set! i (+ i 1))
              (if (== i 3) (continue) (do))
              (var j i64 0)
              (while (< j 4)
                (set! j (+ j 1))
                (if (== j 2) (continue) (do))
                (if (== j 4) (break) (do))
                (set! total (+ total (+ i j)))))
            total))
        (fn loop-break [] -> i64
          (do
            (var x i64 0)
            (while true
              (set! x 5)
              (break))
            x))
        (fn find-first [n i64] -> i64
          (do
            (var i i64 0)
            (while (< i n)
              (set! i (+ i 1))
              (if (== (% i 5) 0)
                  (return i)
                  (do)))
            -1))
        (fn early-match [x i64] -> i64
          (do
            (match x
              (0 (return 100))
              (_ (do)))
            7))
        (fn empty-do [] -> void (do))
        """
        p = Program(src, "flow.cardl")
        self.assertEqual(p.call("nested-loops"), 40)
        self.assertEqual(p.call("loop-break"), 5)
        self.assertEqual(p.call("find-first", [12]), 5)
        self.assertEqual(p.call("find-first", [3]), -1)
        self.assertEqual(p.call("early-match", [0]), 100)
        self.assertEqual(p.call("early-match", [1]), 7)
        self.assertIsNone(p.call("empty-do"))

    def test_cond_if_logical_and_short_circuit(self):
        src = """
        (fn cond-test [x i64] -> str
          (cond
            ((< x 0) "neg")
            ((== x 0) "zero")
            (else "pos")))
        (fn logic [a bool b bool] -> bool (&& (|| a b) (! b)))
        (fn short-circuit [] -> bool
          (do
            (var x i64 0)
            (&& false (do (set! x 1) true))
            (|| true (do (set! x 2) false))
            (== x 0)))
        (fn if-print [c bool] -> void (if c (println "yes")))
        """
        p = Program(src, "cond.cardl")
        self.assertEqual(p.call("cond-test", [-1]), "neg")
        self.assertEqual(p.call("cond-test", [0]), "zero")
        self.assertEqual(p.call("cond-test", [5]), "pos")
        self.assertTrue(p.call("logic", [True, False]))
        self.assertFalse(p.call("logic", [True, True]))
        self.assertTrue(p.call("short-circuit"))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertIsNone(p.call("if-print", [True]))
        self.assertEqual(out.getvalue(), "yes\n")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertIsNone(p.call("if-print", [False]))
        self.assertEqual(out.getvalue(), "")

    def test_structs_fields_and_equality(self):
        src = """
        (module adt)
        (type Point (struct [x f64] [y f64]))
        (type Line (struct [a Point] [b Point]))
        (fn mk-line [] -> Line (Line (Point 1.0 2.0) (Point 3.0 4.0)))
        (fn line-sum [] -> f64
          (+ (field (field (mk-line) a) x)
             (field (field (mk-line) b) y)))
        (fn eq-struct [] -> bool
          (== (Point 1.0 2.0) (Point 1.0 2.0)))
        (fn neq-struct [] -> bool
          (! (== (Point 1.0 2.0) (Point 1.0 3.0))))
        (type E (enum [A] [B i64]))
        (fn eq-enum [] -> bool (== (E.B 3) (E.B 3)))
        (fn eq-enum-unit [] -> bool (== (E.A) (E.A)))
        (fn neq-enum [] -> bool (! (== (E.B 3) (E.A))))
        """
        p = Program(src, "adt.cardl")
        self.assertEqual(p.call("line-sum"), 5.0)
        self.assertTrue(p.call("eq-struct"))
        self.assertTrue(p.call("neq-struct"))
        self.assertTrue(p.call("eq-enum"))
        self.assertTrue(p.call("eq-enum-unit"))
        self.assertTrue(p.call("neq-enum"))

    def test_enums_match_payloads_literals_and_wildcards(self):
        src = """
        (module match)
        (type Inner (enum [A i64] [B] [C]))
        (type Outer (enum [Wrap Inner] [None]))
        (fn nested [o Outer] -> i64
          (match o
            ((Wrap (A n)) n)
            ((Wrap (B)) 7)
            ((Wrap (C)) -1)
            ((None) 0)))
        (fn lit [x i64] -> str
          (match x
            (0 "zero")
            (1 "one")
            (2 "two")
            (_ "many")))
        (fn boolpat [b bool] -> i64
          (match b (true 1) (false 0)))
        (fn strpat [s str] -> i64
          (match s ("hi" 1) ("bye" 2) (_ 0)))
        (fn floatpat [f f64] -> i64
          (match f (1.5 10) (_ 20)))
        (fn bind [x i64] -> i64
          (match (+ x 1) (y (* y 2))))
        (fn multi-body [x i64] -> i64
          (match x
            (0 (var y i64 1) (set! y (+ y 4)) y)
            (_ 0)))
        (fn no-match [x i64] -> i64
          (match x (0 1)))
        """
        # Construct enum values through helpers to avoid host-side wrapping concerns.
        src2 = src + """
        (fn nested-a [] -> i64 (nested (Outer.Wrap (Inner.A 5))))
        (fn nested-b [] -> i64 (nested (Outer.Wrap (Inner.B))))
        (fn nested-c [] -> i64 (nested (Outer.Wrap (Inner.C))))
        (fn nested-none [] -> i64 (nested (Outer.None)))
        """
        p = Program(src2, "match.cardl")
        self.assertEqual(p.call("nested-a"), 5)
        self.assertEqual(p.call("nested-b"), 7)
        self.assertEqual(p.call("nested-c"), -1)
        self.assertEqual(p.call("nested-none"), 0)
        self.assertEqual(p.call("lit", [0]), "zero")
        self.assertEqual(p.call("lit", [1]), "one")
        self.assertEqual(p.call("lit", [2]), "two")
        self.assertEqual(p.call("lit", [99]), "many")
        self.assertEqual(p.call("boolpat", [True]), 1)
        self.assertEqual(p.call("boolpat", [False]), 0)
        self.assertEqual(p.call("strpat", ["hi"]), 1)
        self.assertEqual(p.call("strpat", ["bye"]), 2)
        self.assertEqual(p.call("strpat", ["other"]), 0)
        self.assertEqual(p.call("floatpat", [1.5]), 10)
        self.assertEqual(p.call("floatpat", [2.5]), 20)
        self.assertEqual(p.call("bind", [4]), 10)
        self.assertEqual(p.call("multi-body", [0]), 5)
        self.assertEqual(p.call("multi-body", [1]), 0)
        with self.assertRaises(RuntimeError_):
            p.call("no-match", [5])

    def test_vec_operations_and_bounds(self):
        src = """
        (fn vec-ops [] -> i64
          (do
            (var v (vec i64) (vec-new i64))
            (vec-push! v 10)
            (vec-push! v 20)
            (vec-set! v 1 25)
            (var i u64 0)
            (var s i64 0)
            (while (< i (vec-len v))
              (set! s (+ s (vec-get v i)))
              (set! i (+ i 1)))
            s))
        (fn vec-alias [] -> i64
          (let [v (vec-new i64)]
            (do
              (var w (vec i64) v)
              (vec-push! w 7)
              (vec-get v 0))))
        (fn nested-vec [] -> i64
          (do
            (var v (vec (vec i64)) (vec-new (vec i64)))
            (var inner (vec i64) (vec-new i64))
            (vec-push! inner 5)
            (vec-push! v inner)
            (vec-get (vec-get v 0) 0)))
        (fn bad-get-empty [] -> i64
          (do (var v (vec i64) (vec-new i64)) (vec-get v 0)))
        (fn bad-set-empty [] -> void
          (do (var v (vec i64) (vec-new i64)) (vec-set! v 0 1)))
        (fn bad-get-one [] -> i64
          (do (var v (vec i64) (vec-new i64)) (vec-push! v 1) (vec-get v 1)))
        (fn bad-get-negative [] -> i64
          (do (var v (vec i64) (vec-new i64)) (vec-push! v 1) (vec-get v (as -1 u64))))
        """
        p = Program(src, "vec.cardl")
        self.assertEqual(p.call("vec-ops"), 35)
        self.assertEqual(p.call("vec-alias"), 7)
        self.assertEqual(p.call("nested-vec"), 5)
        for fn in ("bad-get-empty", "bad-set-empty", "bad-get-one", "bad-get-negative"):
            with self.subTest(fn=fn):
                with self.assertRaises(RuntimeError_):
                    p.call(fn)

    def test_bytes_operations_and_bounds(self):
        src = """
        (fn bytes-ops [] -> u64
          (do
            (var b bytes (bytes-new 4))
            (bytes-push! b 65)
            (bytes-push! b 66)
            (bytes-set! b 0 97)
            (+ (bytes-len b)
               (as (bytes-get b 0) u64)
               (as (bytes-get b 1) u64))))
        (fn bytes-cap [] -> u64 (bytes-len (bytes-new 100)))
        (fn bytes-utf8-len [] -> u64 (bytes-len (bytes-from-str "é")))
        (fn bytes-utf8-first [] -> u8 (bytes-get (bytes-from-str "é") 0))
        (fn bytes-utf8-second [] -> u8 (bytes-get (bytes-from-str "é") 1))
        (fn bytes-utf8-str [] -> str (bytes-to-str (bytes-from-str "é")))
        (fn bytes-bad-utf8 [] -> str
          (do
            (var b bytes (bytes-new 1))
            (bytes-push! b 255)
            (bytes-to-str b)))
        (fn bad-get-empty [] -> u8 (bytes-get (bytes-new 0) 0))
        (fn bad-set-empty [] -> void (bytes-set! (bytes-new 0) 0 1))
        (fn bad-get-one [] -> u8
          (do (var b bytes (bytes-new 0)) (bytes-push! b 1) (bytes-get b 1)))
        (fn bad-get-negative [] -> u8
          (do (var b bytes (bytes-new 0)) (bytes-push! b 1) (bytes-get b (as -1 u64))))
        """
        p = Program(src, "bytes.cardl")
        self.assertEqual(p.call("bytes-ops"), 165)
        self.assertEqual(p.call("bytes-cap"), 0)
        self.assertEqual(p.call("bytes-utf8-len"), 2)
        self.assertEqual(p.call("bytes-utf8-first"), 0xC3)
        self.assertEqual(p.call("bytes-utf8-second"), 0xA9)
        self.assertEqual(p.call("bytes-utf8-str"), "é")
        for fn in ("bytes-bad-utf8", "bad-get-empty", "bad-set-empty", "bad-get-one", "bad-get-negative"):
            with self.subTest(fn=fn):
                with self.assertRaises(RuntimeError_):
                    p.call(fn)

    def test_str_operations_and_bounds(self):
        src = """
        (fn concat-one [] -> str (str-concat "a"))
        (fn concat-many [] -> str (str-concat "a" "b" "c"))
        (fn str-len [] -> u64 (len "hello"))
        (fn str-byte-len-ascii [] -> u64 (str-byte-len "hello"))
        (fn str-byte-len-unicode [] -> u64 (str-byte-len "héllo"))
        (fn int-str [] -> str (int->str -42))
        (fn u64-str [x u64] -> str (int->str x))
        (fn float-str [] -> str (float->str 1.5))
        (fn str-get-ok [] -> u64 (as (str-get "AZ" 1) u64))
        (fn str-eq [] -> bool (== "abc" "abc"))
        (fn str-neq [] -> bool (! (== "abc" "abd")))
        (fn bad-get-empty [] -> u8 (str-get "" 0))
        (fn bad-get-end [] -> u8 (str-get "A" 1))
        (fn bad-get-negative [] -> u8 (str-get "A" (as -1 u64)))
        """
        p = Program(src, "str.cardl")
        self.assertEqual(p.call("concat-one"), "a")
        self.assertEqual(p.call("concat-many"), "abc")
        self.assertEqual(p.call("str-len"), 5)
        self.assertEqual(p.call("str-byte-len-ascii"), 5)
        self.assertEqual(p.call("str-byte-len-unicode"), 6)
        self.assertEqual(p.call("int-str"), "-42")
        self.assertEqual(p.call("u64-str", [2**64 - 1]), "18446744073709551615")
        self.assertEqual(p.call("float-str"), "1.5")
        self.assertEqual(p.call("str-get-ok"), 90)
        self.assertTrue(p.call("str-eq"))
        self.assertTrue(p.call("str-neq"))
        for fn in ("bad-get-empty", "bad-get-end", "bad-get-negative"):
            with self.subTest(fn=fn):
                with self.assertRaises(RuntimeError_):
                    p.call(fn)

        assert_type_error(self, "(fn f [] -> u64 (len (bytes-new 0)))", "expected str")
        assert_type_error(self, "(fn f [] -> u64 (str-byte-len (bytes-new 0)))", "expected str")
        assert_type_error(self, "(fn f [] -> u64 (str-byte-len))", "str-byte-len")
        assert_type_error(self, "(fn f [] -> str (str-concat))", "str-concat")
        assert_type_error(self, "(fn f [] -> str (int->str 1.0))", "requires an integer")
        assert_type_error(self, "(fn f [] -> str (float->str 1))", "requires a float")
        assert_type_error(self, "(fn f [i i64] -> u8 (str-get \"a\" i))", "expected u64")

    def test_host_externs(self):
        src = """
        (module host)
        (extern "cardinal" add2 [a i64 b i64] -> i64)
        (extern "cardinal" boom [x i64] -> i64)
        (extern "cardinal" trap [x i64] -> i64)
        (fn use [x i64] -> i64 (add2 x 5))
        (fn call-boom [x i64] -> i64 (boom x))
        (fn call-trap [x i64] -> i64 (trap x))
        """
        def boom(x):
            raise ValueError("bad")

        def trap(x):
            raise RuntimeError_("custom trap")

        p = Program(src, "host.cardl", host_functions={
            "add2": lambda a, b: a + b,
            "boom": boom,
            "trap": trap,
        })
        self.assertEqual(p.checked.externs["add2"].module, "cardinal")
        self.assertEqual(len(p.checked.externs["add2"].params), 2)
        self.assertEqual(str(p.checked.externs["add2"].ret), "i64")
        self.assertEqual(p.call("use", [4]), 9)
        with self.assertRaises(RuntimeError_) as cm:
            p.call("call-boom", [1])
        self.assertIn("host function 'boom' failed: bad", str(cm.exception))
        with self.assertRaises(RuntimeError_) as cm:
            p.call("call-trap", [1])
        self.assertEqual(str(cm.exception), "custom trap")
        with self.assertRaises(RuntimeError_) as cm:
            p.call("add2", [1])
        self.assertIn("expects 2 args", str(cm.exception))

        p_missing = Program(src, "host.cardl")
        with self.assertRaises(RuntimeError_) as cm:
            p_missing.call("use", [1])
        self.assertIn("no host function bound", str(cm.exception))

    def test_arithmetic_division_modulo_and_zero_traps(self):
        src = """
        (fn div-neg [] -> i64 (/ -7 2))
        (fn div-neg2 [] -> i64 (/ 7 -2))
        (fn div-both-neg [] -> i64 (/ -7 -2))
        (fn mod-neg [] -> i64 (% -7 2))
        (fn mod-neg2 [] -> i64 (% 7 -2))
        (fn mod-both-neg [] -> i64 (% -7 -2))
        (fn fdiv [] -> f64 (/ 7.0 2.0))
        (fn fmod [] -> f64 (% 7.5 2.0))
        (fn fmod-neg [] -> f64 (% -7.5 2.0))
        (fn unary-neg [x i8] -> i8 (- x))
        (fn bit-and [x u8] -> u8 (& x 15))
        (fn bit-or [x i8] -> i8 (| x 0))
        (fn bit-xor [a u8 b u8] -> u8 (^ a b))
        (fn shr-signed [x i8] -> i8 (>> x 1))
        (fn shl-ok [x u8] -> u8 (<< x 1))
        """
        p = Program(src, "arith.cardl")
        self.assertEqual(p.call("div-neg"), -3)
        self.assertEqual(p.call("div-neg2"), -3)
        self.assertEqual(p.call("div-both-neg"), 3)
        self.assertEqual(p.call("mod-neg"), -1)
        self.assertEqual(p.call("mod-neg2"), 1)
        self.assertEqual(p.call("mod-both-neg"), -1)
        self.assertEqual(p.call("fdiv"), 3.5)
        self.assertEqual(p.call("fmod"), 1.5)
        self.assertEqual(p.call("fmod-neg"), -1.5)
        self.assertEqual(p.call("unary-neg", [-128]), -128)
        self.assertEqual(p.call("unary-neg", [5]), -5)
        self.assertEqual(p.call("bit-and", [255]), 15)
        self.assertEqual(p.call("bit-or", [-5]), -5)
        self.assertEqual(p.call("bit-xor", [255, 15]), 240)
        self.assertEqual(p.call("shr-signed", [-8]), -4)
        self.assertEqual(p.call("shl-ok", [1]), 2)

        traps = [
            ("(fn f [] -> i64 (/ 1 0))", "division by zero"),
            ("(fn f [] -> i64 (% 1 0))", "modulo by zero"),
            ("(fn f [] -> f64 (/ 1.0 0.0))", "division by zero"),
            ("(fn f [] -> f64 (% 1.0 0.0))", "modulo by zero"),
        ]
        for src_trap, needle in traps:
            with self.subTest(src=src_trap):
                with self.assertRaises(RuntimeError_) as cm:
                    Program(src_trap, "trap.cardl").call("f")
                self.assertIn(needle, str(cm.exception))

    def test_println_and_format_value(self):
        src = """
        (type P (struct [x i64] [y f64]))
        (type E (enum [A] [B i64]))
        (fn show [] -> void
          (do
            (println 1 -2 3.5 true false "hi")
            (println (P 7 2.5))
            (println (E.A) (E.B 9))
            (var v (vec i64) (vec-new i64))
            (vec-push! v 1)
            (vec-push! v 2)
            (println v)
            (var b bytes (bytes-new 0))
            (bytes-push! b 65)
            (bytes-push! b 16)
            (println b)
            (println)))
        """
        p = Program(src, "print.cardl")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertIsNone(p.call("show"))
        self.assertEqual(
            out.getvalue(),
            "1 -2 3.5 true false hi\n"
            "P(x: 7, y: 2.5)\n"
            "E.A E.B(9)\n"
            "[1, 2]\n"
            "bytes(41 10)\n"
            "\n",
        )
        self.assertEqual(format_value(None), "void")
        self.assertEqual(format_value(True), "true")
        self.assertEqual(format_value(False), "false")

class ModuleAndCliTests(unittest.TestCase):
    def test_module_imports_exports_and_declarations_metadata(self):
        src = """
        (module app.core)
        (import cardinal.ipc cardinal.region)
        (import extra.util)
        (export run helper)
        (export other)
        (extern "cardinal" host [x i64] -> i64)
        (type P (struct [x i64]))
        (type E (enum [A] [B i64]))
        (fn helper [x i64] -> i64 x)
        (fn run [] -> i64 (helper 1))
        """
        p = Program(src, "meta.cardl")
        self.assertEqual(p.module, "app.core")
        self.assertEqual(p.checked.module, "app.core")
        self.assertEqual(
            p.checked.imports,
            ["cardinal.ipc", "cardinal.region", "extra.util"],
        )
        self.assertEqual(p.checked.exports, ["run", "helper", "other"])
        self.assertEqual(set(p.functions), {"helper", "run"})
        self.assertIn("P", p.checked.structs)
        self.assertIn("E", p.checked.enums)
        self.assertIn("P", p.checked.type_names)
        self.assertIn("E", p.checked.type_names)
        ext = p.checked.externs["host"]
        self.assertEqual(ext.module, "cardinal")
        self.assertEqual(len(ext.params), 1)
        self.assertEqual(ext.params[0][0], "x")
        self.assertEqual(str(ext.params[0][1]), "i64")
        self.assertEqual(str(ext.ret), "i64")
        self.assertEqual(p.call("run"), 1)

    def _run_cli(self, source, *args):
        tmp_root = "/tmp/opencode" if os.path.isdir("/tmp/opencode") else None
        with tempfile.TemporaryDirectory(dir=tmp_root) as td:
            path = os.path.join(td, "prog.cardl")
            with open(path, "w", encoding="utf-8") as f:
                f.write(source)
            return subprocess.run(
                [sys.executable, INTERPRETER_PATH, path, *args],
                capture_output=True,
                text=True,
                timeout=10,
            )

    def test_cli_usage_and_main_execution(self):
        r = subprocess.run(
            [sys.executable, INTERPRETER_PATH],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(r.returncode, 2)
        self.assertIn("usage", r.stderr.lower())

        cases = [
            ("(module c) (fn main [] -> i64 (+ 20 22))", "42\n"),
            ("(module c) (fn main [] -> f64 1.5)", "1.5\n"),
            ('(module c) (fn main [] -> str "ok")', "ok\n"),
            ('(module c) (fn main [] -> void (println "hi" 7))', "hi 7\n"),
            ("(module c) (fn helper [] -> i64 1)", ""),
        ]
        for src, expected_out in cases:
            with self.subTest(src=src):
                r = self._run_cli(src)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(r.stdout, expected_out)
                self.assertEqual(r.stderr, "")

    def test_cli_check_flag_and_error_exit_codes(self):
        trap_src = "(fn main [] -> i64 (/ 1 0))"
        r = self._run_cli(trap_src)
        self.assertEqual(r.returncode, 1)
        self.assertIn("division by zero", r.stderr)
        r = self._run_cli(trap_src, "--check")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout, "")
        self.assertEqual(r.stderr, "")

        type_src = "(fn main [] -> i64 true)"
        for args in ((), ("--check",)):
            with self.subTest(args=args):
                r = self._run_cli(type_src, *args)
                self.assertEqual(r.returncode, 1)
                self.assertIn("error:", r.stderr)

        parse_src = "(fn main [] -> i64 1"
        for args in ((), ("--check",)):
            with self.subTest(args=args):
                r = self._run_cli(parse_src, *args)
                self.assertEqual(r.returncode, 1)
                self.assertIn("error:", r.stderr)

        args_main_src = "(fn main [x i64] -> i64 x)"
        r = self._run_cli(args_main_src)
        self.assertEqual(r.returncode, 2)
        self.assertIn("main takes arguments", r.stderr)
        r = self._run_cli(args_main_src, "--check")
        self.assertEqual(r.returncode, 0, r.stderr)


class KnownInterpreterBugs(unittest.TestCase):
    """Tests for intended language behavior currently failing in interpreter.py.

    These are kept as normal failing tests (not skipped) so the reference
    implementation bugs are visible and tracked.
    """

    def test_signed_hex_literal_with_exponent_letter(self):
        forms = Parser("-0x1e +0x1E -0xDEAD 0x1e", "hex.cardl").parse_all()
        self.assertEqual(forms, [-30, 30, -0xDEAD, 30])
        p = Program("(fn f [] -> i64 -0x1e)", "hex.cardl")
        self.assertEqual(p.call("f"), -30)

    def test_left_shift_wraps_to_declared_width(self):
        src = """
        (fn shl-u8 [] -> u8 (<< (as 3 u8) 7))
        (fn shl-i8 [] -> i8 (<< (as 64 i8) 1))
        (fn shl-u32 [] -> u32 (<< (as 2 u32) 31))
        """
        p = Program(src, "shift.cardl")
        cases = [
            ("shl-u8", 128),
            ("shl-i8", -128),
            ("shl-u32", 0),
        ]
        for fn, expected in cases:
            with self.subTest(fn=fn):
                self.assertEqual(p.call(fn), expected)

    def test_tail_return_in_non_void_function(self):
        src = "(fn tail [] -> i64 (return 42))"
        p = Program(src, "ret.cardl")
        self.assertEqual(p.call("tail"), 42)

    def test_match_pattern_binding_can_shadow_outer_variable(self):
        src = "(fn f [x i64] -> i64 (match 5 (x x)))"
        p = Program(src, "shadow.cardl")
        self.assertEqual(p.call("f", [9]), 5)

    def test_f32_match_pattern_literal_is_rounded(self):
        src = "(fn f [] -> bool (match (as 0.1 f32) (0.1 true) (_ false)))"
        p = Program(src, "f32pat.cardl")
        self.assertTrue(p.call("f"))

    def test_variadic_f32_addition_rounds_each_operation(self):
        src = "(fn f [] -> f32 (+ 16777216.0 1.0 1.0))"
        p = Program(src, "f32var.cardl")
        expected = f32(f32(16777216.0) + 1.0)
        expected = f32(expected + 1.0)
        self.assertEqual(expected, 16777216.0)
        self.assertEqual(p.call("f"), expected)

    def test_var_in_if_branch_does_not_leak_into_enclosing_scope(self):
        src = "(fn f [c bool] -> i64 (do (if c (var x i64 5) (do)) x))"
        with self.assertRaises(TypeError_):
            Program(src, "scope.cardl")

    def test_match_integer_pattern_literal_range_is_checked(self):
        src = "(fn f [x u8] -> bool (match x (256 true) (_ false)))"
        with self.assertRaises(TypeError_):
            Program(src, "patrange.cardl")


if __name__ == "__main__":
    unittest.main()
