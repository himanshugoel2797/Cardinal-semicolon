import os
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
from interpreter import Program, TypeError_  # noqa: E402
from compiler import compile_source  # noqa: E402
from descriptors import (  # noqa: E402
    DescriptorError,
    decode_descriptors,
    describe_program,
    encode_descriptors,
    schema_compatible,
    interface_compatible,
    interface_schema_hash_from_desc,
)


SOURCE = """
(module demo.ipc)
(reflect)

(type Point
  (struct
    [x f64]
    [y f64]))

(type Packet
  (struct
    [tag u8]
    [len u32]
    [point Point]))

(type Status
  (enum
    [Ok]
    [Failed u32]))

(interface Storage
  (op read [offset u64 length u32] -> u32)
  (op reset [] -> void)
  (oneway notify [event u32 status Status]))

(fn helper [p Packet] -> f64
  (field (field p point) x))

(fn main [] -> i64 0)
"""


class ReflectionTests(unittest.TestCase):
    def test_interface_declarations_and_errors(self):
        p = Program(SOURCE)
        self.assertIn("Storage", p.interfaces)
        iface = p.interfaces["Storage"]
        self.assertEqual([op.name for op in iface.ops], ["read", "reset", "notify"])
        self.assertFalse(iface.ops[0].oneway)
        self.assertTrue(iface.ops[2].oneway)
        self.assertEqual(iface.ops[2].ret.name, "void")
        self.assertEqual([(n, t.name) for n, t in iface.ops[0].params],
                         [("offset", "u64"), ("length", "u32")])

        bad_cases = [
            ("(interface I (op a [] -> i64) (op a [] -> i64))", "duplicate operation"),
            ("(interface I (op a [] -> i64)) (interface I (op b [] -> i64))", "duplicate interface"),
            ("(interface I (oneway n [] -> void))", "oneway name"),
            ("(interface I (op n [] i64))", "-> return-type"),
            ("(interface I (op n [x Unknown] -> i64))", "unknown type"),
            ("(interface I (op n [x i64 x i64] -> i64))", "duplicate interface"),
            ("(interface I (bogus n [] -> i64))", "op"),
            ("(reflect 1)", "takes no arguments"),
        ]
        for src, needle in bad_cases:
            with self.subTest(src=src):
                with self.assertRaises(TypeError_) as cm:
                    Program(src)
                self.assertIn(needle, str(cm.exception).lower())

    def test_describe_program_layout_and_metadata(self):
        p = Program(SOURCE)
        d = p.describe()
        self.assertEqual(d["module"], "demo.ipc")
        self.assertTrue(d["reflect_enabled"])
        types = {t["name"]: t for t in d["types"]}
        # Point: two f64 fields -> offsets 0, 8; size 16, align 8.
        point = types["struct:Point"]
        self.assertEqual(point["kind"], "struct")
        self.assertEqual(point["size"], 16)
        self.assertEqual(point["align"], 8)
        self.assertEqual([(f["name"], f["offset"]) for f in point["fields"]],
                         [("x", 0), ("y", 8)])
        # Packet: u8 @0, u32 @4, Point @8 (align 8) -> size 24, align 8.
        packet = types["struct:Packet"]
        self.assertEqual(packet["size"], 24)
        self.assertEqual(packet["align"], 8)
        self.assertEqual([(f["name"], f["offset"]) for f in packet["fields"]],
                         [("tag", 0), ("len", 4), ("point", 8)])
        status = types["enum:Status"]
        self.assertEqual(status["kind"], "enum")
        self.assertEqual([v["name"] for v in status["variants"]], ["Ok", "Failed"])
        self.assertTrue(status["variants"][1]["has_payload"])
        ifaces = {i["name"]: i for i in d["interfaces"]}
        storage = ifaces["Storage"]
        self.assertEqual(len(storage["ops"]), 3)
        self.assertTrue(storage["ops"][2]["oneway"])
        self.assertEqual(storage["ops"][2]["params"][1]["name"], "status")
        fns = {f["name"]: f for f in d["functions"]}
        self.assertIn("helper", fns)
        self.assertIn("main", fns)
        self.assertFalse(fns["helper"]["extern"])

    def test_descriptor_bytes_optional_and_roundtrip(self):
        plain = Program("(module m) (fn f [] -> i64 1)")
        self.assertFalse(plain.reflect_enabled)
        self.assertIsNone(plain.descriptor_bytes())
        d = plain.describe()
        self.assertFalse(d["reflect_enabled"])
        self.assertEqual(d["interfaces"], [])

        p = Program(SOURCE)
        data = p.descriptor_bytes()
        self.assertIsNotNone(data)
        self.assertTrue(data.startswith(b"CRDT"))
        dec = decode_descriptors(data)
        desc = p.describe()
        self.assertTrue(dec["reflect_enabled"])
        self.assertEqual(dec["types"], desc["types"])
        self.assertEqual(dec["interfaces"], desc["interfaces"])
        # Function ordering in describe is sorted; decoder preserves blob order.
        self.assertEqual(sorted(dec["functions"], key=lambda x: (x["name"], x["extern"])),
                         sorted(desc["functions"], key=lambda x: (x["name"], x["extern"])))

    def test_descriptor_decoder_rejects_bad_input(self):
        p = Program(SOURCE)
        data = p.descriptor_bytes()
        with self.assertRaises(DescriptorError):
            decode_descriptors(b"")
        with self.assertRaises(DescriptorError):
            decode_descriptors(b"BAD!" + data[4:])
        with self.assertRaises(DescriptorError):
            decode_descriptors(data[:-1])
        with self.assertRaises(DescriptorError):
            decode_descriptors(data + b"\x00")
        # Corrupt version.
        bad = bytearray(data)
        bad[4] = 99
        with self.assertRaises(DescriptorError):
            decode_descriptors(bytes(bad))

    def test_schema_hashes_and_compatibility(self):
        a = Program(SOURCE)
        b = Program(SOURCE)
        da, db = a.describe(), b.describe()
        self.assertEqual(da["schema_hash"], db["schema_hash"])
        self.assertNotEqual(da["schema_hash"], 0)
        self.assertTrue(schema_compatible(da, db))
        self.assertTrue(interface_compatible(da, db, "Storage"))
        self.assertEqual(interface_schema_hash_from_desc(da, "Storage"),
                         interface_schema_hash_from_desc(db, "Storage"))
        self.assertFalse(interface_compatible(da, db, "Missing"))

        # Changing an interface signature changes its hash and the overall
        # schema hash, while an unrelated change leaves the interface hash
        # stable.
        changed = Program(SOURCE.replace("-> u32", "-> u64", 1))
        dc = changed.describe()
        self.assertNotEqual(da["schema_hash"], dc["schema_hash"])
        self.assertFalse(interface_compatible(da, dc, "Storage"))
        self.assertNotEqual(interface_schema_hash_from_desc(da, "Storage"),
                            interface_schema_hash_from_desc(dc, "Storage"))

        # Decoder returns the same schema/interface hashes.
        dec = decode_descriptors(a.descriptor_bytes())
        self.assertEqual(dec["schema_hash"], da["schema_hash"])
        self.assertEqual(dec["interfaces"][0]["schema_hash"],
                         da["interfaces"][0]["schema_hash"])

        # Tampering with payload or schema hash is rejected.
        raw = bytearray(a.descriptor_bytes())
        raw[-1] ^= 0x01
        with self.assertRaises(DescriptorError):
            decode_descriptors(bytes(raw))
        raw2 = bytearray(a.descriptor_bytes())
        raw2[8] ^= 0x01
        with self.assertRaises(DescriptorError):
            decode_descriptors(bytes(raw2))

    def test_compiler_emits_optional_descriptor_section(self):
        compiler_src = """
        (module demo.ipc)
        (reflect)
        (type Point (struct [x f64] [y f64]))
        (type Status (enum [Ok] [Failed u32]))
        (interface Storage
          (op read [offset u64 length u32] -> u32)
          (oneway notify [event u32 status Status]))
        (fn helper [x f64] -> f64 (* x 2.0))
        (fn main [] -> i64 0)
        """
        asm = compile_source(compiler_src, "demo.cardl")
        self.assertIn('.section .cardinal_types,"a",@progbits', asm)
        self.assertIn("cardinal_types:", asm)
        self.assertIn("cardinal_types_len", asm)
        # Extract bytes between cardinal_types: and cardinal_types_end: and
        # verify they decode to the same description.
        start = asm.index("cardinal_types:") + len("cardinal_types:")
        end = asm.index("cardinal_types_end:")
        chunk = asm[start:end]
        vals = []
        for line in chunk.splitlines():
            line = line.strip()
            if line.startswith(".byte "):
                vals.extend(int(x.strip()) for x in line[len(".byte "):].split(","))
        raw = bytes(vals)
        dec = decode_descriptors(raw)
        self.assertTrue(dec["reflect_enabled"])
        self.assertIn("Storage", [i["name"] for i in dec["interfaces"]])

        plain_asm = compile_source("(module m) (fn f [] -> i64 1)")
        self.assertNotIn(".cardinal_types", plain_asm)

        clang = shutil.which("clang")
        if clang is not None:
            with tempfile.TemporaryDirectory() as td:
                sp = os.path.join(td, "out.s")
                op = os.path.join(td, "out.o")
                with open(sp, "w", encoding="utf-8") as f:
                    f.write(asm)
                r = subprocess.run([clang, "--target=x86_64-elf", "-c", sp, "-o", op],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                self.assertEqual(r.returncode, 0, r.stderr)

    def test_cli_describe_and_descriptor_out(self):
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "m.cardl")
            desc = os.path.join(td, "m.bin")
            with open(src, "w", encoding="utf-8") as f:
                f.write(SOURCE)
            r = subprocess.run([sys.executable, os.path.join(os.path.dirname(__file__), "..", "interpreter.py"),
                                src, "--describe"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('"Storage"', r.stdout)
            r = subprocess.run([sys.executable, os.path.join(os.path.dirname(__file__), "..", "interpreter.py"),
                                src, "--descriptor-out", desc], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            with open(desc, "rb") as f:
                raw = f.read()
            self.assertTrue(raw.startswith(b"CRDT"))
            decode_descriptors(raw)


if __name__ == "__main__":
    unittest.main()
