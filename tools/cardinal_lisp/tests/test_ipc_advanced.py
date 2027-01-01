import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS_DIR = os.path.abspath(os.path.join(HERE, ".."))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

from interpreter import (  # noqa: E402
    CAP,
    U8,
    U16,
    EnumType,
    EnumValue,
    Program,
    RuntimeError_,
    StructType,
    StructValue,
    TypeError_,
    VecType,
    VecValue,
)
from ipcgen import (  # noqa: E402
    IPCGenError,
    generate_stubs,
    generate_stubs_from_source,
)
from descriptors import (  # noqa: E402
    DescriptorError,
    MAGIC,
    MAX_FUNCTIONS,
    MAX_INTERFACES,
    MAX_MEMBERS,
    MAX_STRING,
    MAX_TYPES,
    VERSION,
    decode_descriptors,
    describe_program,
    encode_descriptors,
    fnv1a64,
    interface_compatible,
    interface_schema_hash,
    interface_schema_hash_from_desc,
    interface_schema_hash_from_desc,
    schema_compatible,
    type_id,
)
from c_bridge import generate_header, generate_source  # noqa: E402


# ---------------------------------------------------------------------------
# IPC helpers
# ---------------------------------------------------------------------------


class MockIPC:
    def __init__(self, valid_caps=(5, 7, 9), handler=None):
        self.calls = []
        self.oneway_calls = []
        self.valid_caps = set(int(c) for c in valid_caps)
        self.handler = handler
        self.reply_override = None

    def cap_valid(self, c):
        return int(c) in self.valid_caps

    def ipc_call(self, endpoint, op, req):
        req = bytes(req)
        self.calls.append((int(endpoint), int(op), req))
        if self.reply_override is not None:
            return bytearray(self.reply_override)
        if self.handler is not None:
            return bytearray(self.handler(int(endpoint), int(op), req))
        return bytearray(req)

    def ipc_call_oneway(self, endpoint, op, req):
        self.oneway_calls.append((int(endpoint), int(op), bytes(req)))
        return None


def build_ipc(source, max_wire=None, transport=None):
    checked = Program(source).checked
    if max_wire is None:
        stubs = generate_stubs(checked)
    else:
        stubs = generate_stubs(checked, max_wire=max_wire)
    t = transport if transport is not None else MockIPC()
    host = {
        "ipc-cap-valid": t.cap_valid,
        "ipc-call": t.ipc_call,
        "ipc-call-oneway": t.ipc_call_oneway,
    }
    return Program(source + "\n" + stubs, host_functions=host), t


def assert_type_error(tc, src, needle=None):
    with tc.assertRaises(TypeError_) as cm:
        Program(src, "test.cardl")
    if needle is not None:
        tc.assertIn(needle.lower(), str(cm.exception).lower())
    return cm.exception


# ---------------------------------------------------------------------------
# Dynamic wire codecs
# ---------------------------------------------------------------------------


DYNAMIC_SOURCE = """
(module adv.dynamic)
(type Inner (struct [name str] [c cap]))
(type Outer
  (struct
    [items (vec Inner)]
    [nums (vec (vec u32))]
    [data bytes]))
(interface Dyn
  (op echo-bytes [data bytes] -> bytes)
  (op echo-str [s str] -> str)
  (op echo-outer [o Outer] -> Outer)
  (op echo-u16s [xs (vec u16)] -> (vec u16))
  (op echo-nested [xs (vec (vec u32))] -> (vec (vec u32)))
  (oneway send-str [s str]))
(fn Dyn-echo-bytes-impl [data bytes] -> bytes data)
(fn Dyn-echo-str-impl [s str] -> str s)
(fn Dyn-echo-outer-impl [o Outer] -> Outer o)
(fn Dyn-echo-u16s-impl [xs (vec u16)] -> (vec u16) xs)
(fn Dyn-echo-nested-impl [xs (vec (vec u32))] -> (vec (vec u32)) xs)
(fn Dyn-send-str-impl [s str] -> void (do))
(fn mk-u16s [] -> (vec u16)
  (let [v (vec-new u16)]
    (do (vec-push! v 7) (vec-push! v 300) v)))
(fn mk-nested [] -> (vec (vec u32))
  (let [outer (vec-new (vec u32))]
    (do
      (vec-push! outer (vec-new u32))
      (let [inner (vec-new u32)]
        (do
          (vec-push! inner 1)
          (vec-push! inner 4294967295)
          (vec-push! outer inner)
          (vec-push! outer (vec-new u32))
          outer)))))
(fn mk-outer [s str] -> Outer
  (let [items (vec-new Inner)]
    (do
      (vec-push! items (Inner s (as (as 7 u64) cap)))
      (vec-push! items (Inner "" (as (as 5 u64) cap)))
      (Outer items (mk-nested) (bytes-from-str "xy")))))
(fn outer-item-name [o Outer idx u64] -> str
  (field (vec-get (field o items) idx) name))
(fn outer-item-cap [o Outer idx u64] -> cap
  (field (vec-get (field o items) idx) c))
(fn outer-items-len [o Outer] -> u64 (vec-len (field o items)))
(fn outer-data-len [o Outer] -> u64 (bytes-len (field o data)))
(fn outer-num [o Outer i u64 j u64] -> u32
  (vec-get (vec-get (field o nums) i) j))
(fn vec-u16-len [v (vec u16)] -> u64 (vec-len v))
(fn vec-u16-at [v (vec u16) i u64] -> u16 (vec-get v i))
(fn nested-len [v (vec (vec u32))] -> u64 (vec-len v))
(fn nested-inner-len [v (vec (vec u32)) i u64] -> u64
  (vec-len (vec-get v i)))
(fn nested-inner-val [v (vec (vec u32)) i u64 j u64] -> u32
  (vec-get (vec-get v i) j))
"""


class DynamicWireCodecTests(unittest.TestCase):
    def test_bytes_and_string_codecs_include_empty_and_unicode(self):
        p, t = build_ipc(DYNAMIC_SOURCE)

        # Empty bytes: u32 length 0, no payload.
        out = p.call("Dyn-echo-bytes", [5, b""])
        self.assertEqual(bytes(out), b"")
        self.assertEqual(t.calls[-1], (5, 0, struct.pack("<I", 0)))

        # Multi-byte binary payload.
        payload = b"\x00\x01\xfe\xffab"
        out = p.call("Dyn-echo-bytes", [5, payload])
        self.assertEqual(bytes(out), payload)
        self.assertEqual(t.calls[-1][2], struct.pack("<I", len(payload)) + payload)

        # Empty string and multi-byte UTF-8 string; length prefix is bytes.
        self.assertEqual(p.call("Dyn-echo-str", [5, ""]), "")
        self.assertEqual(t.calls[-1][2], struct.pack("<I", 0))
        text = "héllo 🌍 中文"
        encoded = text.encode("utf-8")
        self.assertEqual(p.call("Dyn-echo-str", [5, text]), text)
        self.assertEqual(t.calls[-1][2], struct.pack("<I", len(encoded)) + encoded)

        # Server path echoes the same dynamic bytes/string.
        raw_str = struct.pack("<I", len(encoded)) + encoded
        self.assertEqual(bytes(p.call("Dyn-echo-str-server", [bytearray(raw_str)])), raw_str)
        raw_bytes = struct.pack("<I", len(payload)) + payload
        self.assertEqual(bytes(p.call("Dyn-echo-bytes-server", [bytearray(raw_bytes)])), raw_bytes)

        # Invalid UTF-8 is rejected both on decode from the server and client reply.
        bad_utf8 = bytearray(struct.pack("<I", 2) + b"\xff\xfe")
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Dyn-echo-str-server", [bad_utf8])
        self.assertIn("utf-8", str(cm.exception).lower())
        t.reply_override = struct.pack("<I", 1) + b"\xff"
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Dyn-echo-str", [5, "x"])
        self.assertIn("utf-8", str(cm.exception).lower())

        # Oneway dynamic string still encodes with byte length and no reply.
        p.call("Dyn-send-str", [5, "hé"])
        self.assertEqual(t.oneway_calls[-1], (5, 5, struct.pack("<I", 3) + "hé".encode("utf-8")))
        self.assertIsNone(p.call("Dyn-send-str", [5, ""]))

    def test_vector_and_nested_collection_codecs(self):
        p, t = build_ipc(DYNAMIC_SOURCE)

        # Empty vector: just a zero u32 count.
        p.call("Dyn-echo-u16s", [5, VecValue(VecType(U16), [])])
        self.assertEqual(t.calls[-1][2], struct.pack("<I", 0))

        xs = p.call("mk-u16s", [])
        out = p.call("Dyn-echo-u16s", [5, xs])
        self.assertEqual(p.call("vec-u16-len", [out]), 2)
        self.assertEqual(p.call("vec-u16-at", [out, 0]), 7)
        self.assertEqual(p.call("vec-u16-at", [out, 1]), 300)
        expected_u16s = struct.pack("<I", 2) + struct.pack("<HH", 7, 300)
        self.assertEqual(t.calls[-1][2], expected_u16s)
        self.assertEqual(bytes(p.call("Dyn-echo-u16s-server", [bytearray(expected_u16s)])),
                         expected_u16s)

        # Nested vec: empty inner, non-empty inner with u32 max, trailing empty.
        nested = p.call("mk-nested", [])
        out = p.call("Dyn-echo-nested", [5, nested])
        self.assertEqual(p.call("nested-len", [out]), 3)
        self.assertEqual(p.call("nested-inner-len", [out, 0]), 0)
        self.assertEqual(p.call("nested-inner-len", [out, 1]), 2)
        self.assertEqual(p.call("nested-inner-val", [out, 1, 0]), 1)
        self.assertEqual(p.call("nested-inner-val", [out, 1, 1]), 4294967295)
        self.assertEqual(p.call("nested-inner-len", [out, 2]), 0)
        expected_nested = (
            struct.pack("<I", 3)
            + struct.pack("<I", 0)
            + struct.pack("<IIII", 2, 1, 4294967295, 0)[:-4]
            + struct.pack("<I", 0)
        )
        self.assertEqual(t.calls[-1][2], expected_nested)

        # Struct containing nested dynamic fields and capability fields.
        outer = p.call("mk-outer", ["héllo 🌍"])
        out = p.call("Dyn-echo-outer", [5, outer])
        self.assertEqual(p.call("outer-items-len", [out]), 2)
        self.assertEqual(p.call("outer-item-name", [out, 0]), "héllo 🌍")
        self.assertEqual(p.call("outer-item-name", [out, 1]), "")
        self.assertEqual(p.call("outer-item-cap", [out, 0]), 7)
        self.assertEqual(p.call("outer-item-cap", [out, 1]), 5)
        self.assertEqual(p.call("outer-data-len", [out]), 2)
        self.assertEqual(p.call("outer-num", [out, 1, 1]), 4294967295)
        req = t.calls[-1][2]
        self.assertTrue(req.startswith(struct.pack("<I", 2)))
        # Server echo and dispatch produce the same dynamic struct bytes.
        self.assertEqual(bytes(p.call("Dyn-echo-outer-server", [bytearray(req)])), req)
        self.assertEqual(bytes(p.call("Dyn-dispatch", [2, bytearray(req)])), req)


# ---------------------------------------------------------------------------
# Primitive widths, enums, bounds and max_wire
# ---------------------------------------------------------------------------


WIDTH_SOURCE = """
(module adv.widths)
(interface Widths
  (op i8 [v i8] -> i8)
  (op u8 [v u8] -> u8)
  (op i16 [v i16] -> i16)
  (op u16 [v u16] -> u16)
  (op i32 [v i32] -> i32)
  (op u32 [v u32] -> u32)
  (op i64 [v i64] -> i64)
  (op u64 [v u64] -> u64)
  (op f32 [v f32] -> f32)
  (op f64 [v f64] -> f64)
  (op bool [v bool] -> bool)
  (op cap [v cap] -> cap))
(fn Widths-i8-impl [v i8] -> i8 v)
(fn Widths-u8-impl [v u8] -> u8 v)
(fn Widths-i16-impl [v i16] -> i16 v)
(fn Widths-u16-impl [v u16] -> u16 v)
(fn Widths-i32-impl [v i32] -> i32 v)
(fn Widths-u32-impl [v u32] -> u32 v)
(fn Widths-i64-impl [v i64] -> i64 v)
(fn Widths-u64-impl [v u64] -> u64 v)
(fn Widths-f32-impl [v f32] -> f32 v)
(fn Widths-f64-impl [v f64] -> f64 v)
(fn Widths-bool-impl [v bool] -> bool v)
(fn Widths-cap-impl [v cap] -> cap v)
"""


class PrimitiveWireTests(unittest.TestCase):
    def test_all_primitive_widths_little_endian(self):
        p, t = build_ipc(WIDTH_SOURCE)
        cases = [
            ("i8", -128, b"\x80"),
            ("i8", 127, b"\x7f"),
            ("u8", 0, b"\x00"),
            ("u8", 255, b"\xff"),
            ("i16", -32768, struct.pack("<h", -32768)),
            ("i16", 32767, struct.pack("<h", 32767)),
            ("u16", 65535, struct.pack("<H", 65535)),
            ("i32", -2147483648, struct.pack("<i", -2147483648)),
            ("u32", 4294967295, struct.pack("<I", 4294967295)),
            ("i64", -9223372036854775808, struct.pack("<q", -9223372036854775808)),
            ("u64", 18446744073709551615, struct.pack("<Q", 18446744073709551615)),
            ("f32", 1.5, struct.pack("<f", 1.5)),
            ("f32", -0.0, struct.pack("<f", -0.0)),
            ("f32", float("inf"), struct.pack("<f", float("inf"))),
            ("f64", 0.1, struct.pack("<d", 0.1)),
            ("f64", -0.0, struct.pack("<d", -0.0)),
            ("f64", float("-inf"), struct.pack("<d", float("-inf"))),
            ("bool", True, b"\x01"),
            ("bool", False, b"\x00"),
            ("cap", 7, struct.pack("<Q", 7)),
        ]
        op_indices = {
            "i8": 0, "u8": 1, "i16": 2, "u16": 3, "i32": 4, "u32": 5,
            "i64": 6, "u64": 7, "f32": 8, "f64": 9, "bool": 10, "cap": 11,
        }
        for op, value, expected in cases:
            with self.subTest(op=op, value=value):
                out = p.call(f"Widths-{op}", [5, value])
                self.assertEqual(t.calls[-1], (5, op_indices[op], expected))
                if op == "f32" and isinstance(value, float) and value == 0.0:
                    self.assertEqual(math.copysign(1.0, out), -1.0)
                elif op == "f64" and isinstance(value, float) and value == 0.0:
                    self.assertEqual(math.copysign(1.0, out), -1.0)
                elif isinstance(value, float) and math.isinf(value):
                    self.assertTrue(math.isinf(out))
                    self.assertEqual(math.copysign(1.0, out), math.copysign(1.0, value))
                else:
                    self.assertEqual(out, value)

        # Bool rejects values other than 0/1 on both client reply and server request.
        t.reply_override = b"\x02"
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Widths-bool", [5, True])
        self.assertIn("wire bool out of range", str(cm.exception))
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Widths-bool-server", [bytearray(b"\xff")])
        self.assertIn("wire bool out of range", str(cm.exception))

        # Cap is validated on decode as well as encode.
        t.reply_override = struct.pack("<Q", 0)
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Widths-cap", [5, 7])
        self.assertIn("invalid capability", str(cm.exception))
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Widths-cap-server", [bytearray(struct.pack("<Q", 0))])
        self.assertIn("invalid capability", str(cm.exception))

        # Exact fixed-size checks on replies and server requests.
        t.reply_override = b"\x01\x02\x03"
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Widths-u32", [5, 1])
        self.assertIn("wire size mismatch", str(cm.exception))
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Widths-u32-server", [bytearray(b"\x01\x02\x03")])
        self.assertIn("wire size mismatch", str(cm.exception))
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Widths-u32-server", [bytearray(b"\x01\x02\x03\x04\x05")])
        self.assertIn("wire size mismatch", str(cm.exception))

    def test_usize_wire_codec(self):
        src = """
        (module adv.usize)
        (interface Widths (op usize [v usize] -> usize))
        (fn Widths-usize-impl [v usize] -> usize v)
        """
        p, t = build_ipc(src)
        self.assertEqual(p.call("Widths-usize", [5, 18446744073709551615]),
                         18446744073709551615)
        self.assertEqual(t.calls[-1][2], struct.pack("<Q", 18446744073709551615))
        self.assertEqual(bytes(p.call("Widths-usize-server",
                                      [bytearray(struct.pack("<Q", 42))])),
                         struct.pack("<Q", 42))

    def test_enum_encoding_padding_and_dynamic_payload_rules(self):
        src = """
        (module adv.enum)
        (type Color (enum [Red] [Green u16] [Blue u32]))
        (interface En
          (op echo-color [c Color] -> Color)
          (oneway send-color [c Color]))
        (fn En-echo-color-impl [c Color] -> Color c)
        (fn En-send-color-impl [c Color] -> void (do))
        (fn mk-red [] -> Color (Color.Red))
        (fn mk-green [x u16] -> Color (Color.Green x))
        (fn mk-blue [x u32] -> Color (Color.Blue x))
        """
        p, t = build_ipc(src)

        # Encoding uses a fixed u32 tag followed by a zero-padded payload area.
        p.call("En-send-color", [5, p.call("mk-red", [])])
        self.assertEqual(t.oneway_calls[-1][2], struct.pack("<II", 0, 0))
        p.call("En-send-color", [5, p.call("mk-green", [0x1234])])
        self.assertEqual(t.oneway_calls[-1][2],
                         struct.pack("<I", 1) + struct.pack("<H", 0x1234) + b"\x00\x00")
        p.call("En-send-color", [5, p.call("mk-blue", [0xAABBCCDD])])
        self.assertEqual(t.oneway_calls[-1][2], struct.pack("<II", 2, 0xAABBCCDD))

        # Server path works for the maximum-payload variant.
        blue_req = bytearray(struct.pack("<II", 2, 0xAABBCCDD))
        self.assertEqual(bytes(p.call("En-echo-color-server", [blue_req])),
                         struct.pack("<II", 2, 0xAABBCCDD))
        # Invalid tags trap.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("En-echo-color-server", [bytearray(struct.pack("<II", 9, 0))])
        self.assertIn("invalid enum tag", str(cm.exception))
        t.reply_override = struct.pack("<II", 9, 0)
        with self.assertRaises(RuntimeError_) as cm:
            p.call("En-echo-color", [5, p.call("mk-blue", [1])])
        self.assertIn("invalid enum tag", str(cm.exception))

        # Enums with any dynamic payload switch to tag + unpadded payload.
        src_dyn = """
        (type DynE (enum [Empty] [Data bytes] [Text str] [Nums (vec u8)] [Fixed u16]))
        (interface DE
          (op echo [e DynE] -> DynE)
          (oneway send [e DynE]))
        (fn DE-echo-impl [e DynE] -> DynE e)
        (fn DE-send-impl [e DynE] -> void (do))
        (fn mk-empty [] -> DynE (DynE.Empty))
        (fn mk-data [b bytes] -> DynE (DynE.Data b))
        (fn mk-text [s str] -> DynE (DynE.Text s))
        (fn mk-nums [] -> DynE
          (let [v (vec-new u8)]
            (do (vec-push! v 1) (vec-push! v 2) (DynE.Nums v))))
        (fn mk-fixed [x u16] -> DynE (DynE.Fixed x))
        """
        pd, td = build_ipc(src_dyn)
        pd.call("DE-send", [5, pd.call("mk-empty", [])])
        self.assertEqual(td.oneway_calls[-1][2], struct.pack("<I", 0))
        pd.call("DE-send", [5, pd.call("mk-data", [b"ab"])])
        self.assertEqual(td.oneway_calls[-1][2],
                         struct.pack("<I", 1) + struct.pack("<I", 2) + b"ab")
        pd.call("DE-send", [5, pd.call("mk-text", ["hé"])])
        self.assertEqual(td.oneway_calls[-1][2],
                         struct.pack("<I", 2) + struct.pack("<I", 3) + "hé".encode("utf-8"))
        pd.call("DE-send", [5, pd.call("mk-nums", [])])
        self.assertEqual(td.oneway_calls[-1][2],
                         struct.pack("<I", 3) + struct.pack("<I", 2) + bytes([1, 2]))
        pd.call("DE-send", [5, pd.call("mk-fixed", [0x1234])])
        self.assertEqual(td.oneway_calls[-1][2],
                         struct.pack("<I", 4) + struct.pack("<H", 0x1234))

        # Dynamic enum variants roundtrip through client and server stubs.
        cases = [
            ("Empty", pd.call("mk-empty", []), None),
            ("Data", pd.call("mk-data", [b"xyz"]), b"xyz"),
            ("Text", pd.call("mk-text", ["hé"]), "hé"),
            ("Fixed", pd.call("mk-fixed", [7]), 7),
        ]
        for variant, val, payload in cases:
            with self.subTest(dynamic_enum=variant):
                out = pd.call("DE-echo", [5, val])
                self.assertEqual(out.variant, variant)
                if variant == "Data":
                    self.assertEqual(bytes(out.payload), payload)
                elif variant == "Text":
                    self.assertEqual(out.payload, payload)
                else:
                    self.assertEqual(out.payload, payload)
        # Server decode path handles dynamic enum request.
        req = bytearray(struct.pack("<I", 1) + struct.pack("<I", 2) + b"ok")
        rep = bytes(pd.call("DE-echo-server", [req]))
        self.assertEqual(rep, struct.pack("<I", 1) + struct.pack("<I", 2) + b"ok")
        with self.assertRaises(RuntimeError_) as cm:
            pd.call("DE-echo-server", [bytearray(struct.pack("<I", 99))])
        self.assertIn("invalid enum tag", str(cm.exception))

    def test_enum_roundtrip_all_variants(self):
        src = """
        (module adv.enum.rt)
        (type Color (enum [Red] [Green u16] [Blue u32]))
        (type Inner (struct [x i8] [y i16]))
        (type Mixed (enum [Empty] [Small u8] [Pair Inner] [Full u32]))
        (interface En
          (op echo-color [c Color] -> Color)
          (op echo-mixed [m Mixed] -> Mixed))
        (fn En-echo-color-impl [c Color] -> Color c)
        (fn En-echo-mixed-impl [m Mixed] -> Mixed m)
        (fn mk-red [] -> Color (Color.Red))
        (fn mk-green [x u16] -> Color (Color.Green x))
        (fn mk-blue [x u32] -> Color (Color.Blue x))
        (fn mk-empty [] -> Mixed (Mixed.Empty))
        (fn mk-small [x u8] -> Mixed (Mixed.Small x))
        (fn mk-pair [x i8 y i16] -> Mixed (Mixed.Pair (Inner x y)))
        (fn mk-full [x u32] -> Mixed (Mixed.Full x))
        """
        p, _ = build_ipc(src)
        color_cases = [
            ("red", p.call("mk-red", []), "Red", None),
            ("green", p.call("mk-green", [0x1234]), "Green", 0x1234),
            ("blue", p.call("mk-blue", [0xAABBCCDD]), "Blue", 0xAABBCCDD),
        ]
        for label, value, variant, payload in color_cases:
            with self.subTest(kind="color", variant=variant):
                out = p.call("En-echo-color", [5, value])
                self.assertEqual(out.variant, variant)
                self.assertEqual(out.payload, payload)

        mixed_cases = [
            ("empty", p.call("mk-empty", []), "Empty", None),
            ("small", p.call("mk-small", [0xAB]), "Small", 0xAB),
            ("full", p.call("mk-full", [0xDEADBEEF]), "Full", 0xDEADBEEF),
        ]
        for label, value, variant, payload in mixed_cases:
            with self.subTest(kind="mixed", variant=variant):
                out = p.call("En-echo-mixed", [5, value])
                self.assertEqual(out.variant, variant)
                self.assertEqual(out.payload, payload)

        # Struct payload smaller than the maximum payload area (3 vs 4 bytes).
        with self.subTest(kind="mixed", variant="Pair"):
            out = p.call("En-echo-mixed", [5, p.call("mk-pair", [-5, 1234])])
            self.assertEqual(out.variant, "Pair")
            self.assertEqual(out.payload.fields["x"], -5)
            self.assertEqual(out.payload.fields["y"], 1234)

        # Server paths for the padded variants.
        for raw, expected in [
            (struct.pack("<II", 0, 0), struct.pack("<II", 0, 0)),
            (struct.pack("<I", 1) + struct.pack("<H", 0x1234) + b"\x00\x00",
             struct.pack("<I", 1) + struct.pack("<H", 0x1234) + b"\x00\x00"),
        ]:
            with self.subTest(kind="server-color", raw=raw):
                self.assertEqual(bytes(p.call("En-echo-color-server", [bytearray(raw)])), expected)


class WireBoundsAndMaxWireTests(unittest.TestCase):
    def test_dynamic_truncation_trailing_and_bounds(self):
        p, t = build_ipc(DYNAMIC_SOURCE)

        # Trailing bytes after dynamic bytes payload.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Dyn-echo-bytes-server",
                   [bytearray(struct.pack("<I", 1) + b"ab")])
        self.assertIn("wire size mismatch", str(cm.exception))

        # Client reply with trailing bytes also fails cursor-end check.
        t.reply_override = struct.pack("<I", 1) + b"ab"
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Dyn-echo-bytes", [5, b"x"])
        self.assertIn("wire size mismatch", str(cm.exception))

        # Truncated length prefix, payload, vector element and nested data.
        truncated_cases = [
            ("Dyn-echo-bytes-server", b""),
            ("Dyn-echo-bytes-server", struct.pack("<I", 4) + b"ab"),
            ("Dyn-echo-str-server", struct.pack("<I", 10) + b"hi"),
            ("Dyn-echo-u16s-server", struct.pack("<I", 3) + struct.pack("<H", 1)),
            ("Dyn-echo-nested-server",
             struct.pack("<I", 1) + struct.pack("<I", 2) + struct.pack("<I", 1)),
        ]
        for fn, raw in truncated_cases:
            with self.subTest(fn=fn, raw=raw):
                with self.assertRaises(RuntimeError_) as cm:
                    p.call(fn, [bytearray(raw)])
                self.assertIn("out of bounds", str(cm.exception).lower())

        # Truncated primitive and struct in server request.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Dyn-echo-outer-server", [bytearray(struct.pack("<I", 1))])
        self.assertIn("out of bounds", str(cm.exception).lower())

        # Dynamic reply truncation (length says 4, only 2 bytes follow).
        t.reply_override = struct.pack("<I", 4) + b"ab"
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Dyn-echo-bytes", [5, b"x"])
        self.assertIn("out of bounds", str(cm.exception).lower())

    def test_max_wire_boundaries_client_server_and_reply(self):
        src = """
        (module adv.tiny)
        (interface Tiny
          (op echo [data bytes] -> bytes)
          (op big [data bytes] -> bytes)
          (oneway send [data bytes]))
        (fn Tiny-echo-impl [data bytes] -> bytes data)
        (fn Tiny-big-impl [data bytes] -> bytes (bytes-from-str "123456789"))
        (fn Tiny-send-impl [data bytes] -> void (do))
        """
        p, t = build_ipc(src, max_wire=8)

        # Exactly max_wire (4-byte length + 4 data bytes) is allowed.
        out = p.call("Tiny-echo", [5, b"1234"])
        self.assertEqual(bytes(out), b"1234")
        self.assertEqual(t.calls[-1][2], struct.pack("<I", 4) + b"1234")
        self.assertEqual(bytes(p.call("Tiny-echo-server", [bytearray(struct.pack("<I", 4) + b"1234")])),
                         struct.pack("<I", 4) + b"1234")

        # One byte over max_wire fails on client request, oneway request, server request.
        for call in (
            lambda: p.call("Tiny-echo", [5, b"12345"]),
            lambda: p.call("Tiny-send", [5, b"12345"]),
            lambda: p.call("Tiny-echo-server",
                           [bytearray(struct.pack("<I", 5) + b"12345")]),
        ):
            with self.assertRaises(RuntimeError_) as cm:
                call()
            self.assertIn("wire size exceeds limit", str(cm.exception))
        self.assertEqual(len(t.oneway_calls), 0)

        # Client reply over max_wire fails before decode.
        t.reply_override = struct.pack("<I", 5) + b"12345"
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Tiny-echo", [5, b"x"])
        self.assertIn("wire size exceeds limit", str(cm.exception))

        # Server reply over max_wire fails during encode-side bound check.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Tiny-big-server", [bytearray(struct.pack("<I", 0))])
        self.assertIn("wire size exceeds limit", str(cm.exception))

        # Dynamic dispatch also enforces the bound.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Tiny-dispatch",
                   [0, bytearray(struct.pack("<I", 5) + b"12345")])
        self.assertIn("wire size exceeds limit", str(cm.exception))

    def test_dynamic_encode_prechecks_before_allocation(self):
        src = """
        (module adv.precheck)
        (type Dyn (struct [name str] [data bytes] [nums (vec u16)]))
        (interface I
          (op echo [p Dyn] -> Dyn)
          (op echo-bytes [data bytes] -> bytes)
          (oneway send-vec [xs (vec bytes)])
          (op echo-str [s str] -> str))
        (fn I-echo-impl [p Dyn] -> Dyn p)
        (fn I-echo-bytes-impl [data bytes] -> bytes data)
        (fn I-send-vec-impl [xs (vec bytes)] -> void (do))
        (fn I-echo-str-impl [s str] -> str s)
        (fn mk-dyn [name str data bytes] -> Dyn
          (let [v (vec-new u16)]
            (do (vec-push! v 7) (Dyn name data v))))
        (fn mk-vec-bytes [] -> (vec bytes)
          (let [v (vec-new bytes)]
            (do
              (vec-push! v (bytes-from-str "a"))
              (vec-push! v (bytes-from-str "bc"))
              v)))
        """
        checked = Program(src).checked
        stubs = generate_stubs(checked, max_wire=32)
        self.assertIn("(fn cardinal-wire-size-s_Dyn", stubs)
        self.assertIn("(fn cardinal-wire-size-v_u16", stubs)
        self.assertIn("cardinal-wire-size-bytes", stubs)
        self.assertIn("cardinal-wire-size-str", stubs)
        self.assertIn("cardinal-wire-precheck", stubs)

        def fn_block(name):
            start = stubs.index(f"(fn {name} ")
            nxt = stubs.find("\n(fn ", start + 1)
            return stubs[start:nxt if nxt != -1 else len(stubs)]

        client = fn_block("I-echo")
        self.assertLess(client.index("cardinal-wire-size-s_Dyn"), client.index("bytes-new"))
        self.assertLess(client.index("cardinal-wire-size-add"), client.index("bytes-new"))
        server = fn_block("I-echo-server")
        self.assertLess(server.index("cardinal-wire-precheck"), server.index("bytes-new"))
        vec_client = fn_block("I-send-vec")
        self.assertLess(vec_client.index("cardinal-wire-size-v_bytes"), vec_client.index("bytes-new"))

        p, t = build_ipc(src, max_wire=32)
        dyn = p.call("mk-dyn", ["abc", b"xyz"])
        out = p.call("I-echo", [5, dyn])
        self.assertEqual(p.call("I-echo-str", [5, "ok"]), "ok")
        # 4 + (4+1) + (4+2) = 15 fits; an oversized vector traps before transport.
        vb = p.call("mk-vec-bytes", [])
        self.assertIsNone(p.call("I-send-vec", [5, vb]))
        self.assertEqual(len(t.oneway_calls), 1)
        big = p.call("mk-dyn", ["abcdefghijklmnop", b"12345678"])
        before_calls = len(t.calls)
        with self.assertRaises(RuntimeError_) as cm:
            p.call("I-echo", [5, big])
        self.assertIn("wire size exceeds limit", str(cm.exception))
        self.assertEqual(len(t.calls), before_calls)
        # Oversized oneway request also traps before transport.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("I-echo-str", [5, "é" * 15])  # 4 + 30 > 32
        self.assertIn("wire size exceeds limit", str(cm.exception))
        # Server reply size is prechecked too (impl returns fixed oversized str).
        src_big = """
        (interface B (op big [x bytes] -> bytes))
        (fn B-big-impl [x bytes] -> bytes (bytes-from-str "123456789"))
        """
        pb, tb = build_ipc(src_big, max_wire=8)
        before = len(tb.calls)
        with self.assertRaises(RuntimeError_) as cm:
            pb.call("B-big-server", [bytearray(struct.pack("<I", 0))])
        self.assertIn("wire size exceeds limit", str(cm.exception))
        self.assertEqual(len(tb.calls), before)

    def test_generator_rejects_unsupported_wire_shapes(self):
        bad_sources = [
            "(interface I (op f [x void] -> u32))",
            "(type Node (struct [next Node])) (interface I (op f [n Node] -> void))",
            "(type E (enum [A E])) (interface I (op f [e E] -> void))",
        ]
        for src in bad_sources:
            with self.subTest(src=src):
                with self.assertRaises(IPCGenError):
                    generate_stubs(Program(src).checked)

        with self.assertRaises(IPCGenError):
            generate_stubs(Program("(interface I (op f [x u32] -> u32))").checked, ["Nope"])
        with self.assertRaises(IPCGenError):
            generate_stubs(Program("(interface I)").checked)

        # generate_stubs_from_source delegates with the same limits.
        stubs = generate_stubs_from_source(
            "(interface I (op echo [x bytes] -> bytes))", max_wire=5)
        self.assertIn("wire-require-max req 5", stubs)
        self.assertIn("wire-require-max rep 5", stubs)


# ---------------------------------------------------------------------------
# Capability validation, server/dispatch/oneway behavior
# ---------------------------------------------------------------------------


CAP_SOURCE = """
(module adv.caps)
(type WithCap (struct [c cap] [n u32]))
(type EnumCap (enum [Has WithCap] [Other WithCap]))
(type DynCap (struct [items (vec WithCap)] [cs (vec cap)] [e EnumCap]))
(interface Caps
  (op direct [c cap] -> cap)
  (op struct-cap [w WithCap] -> WithCap)
  (op vec-cap [cs (vec cap)] -> (vec cap))
  (op nested-vec [vs (vec (vec cap))] -> (vec (vec cap)))
  (op enum-cap [e EnumCap] -> EnumCap)
  (op dyn [d DynCap] -> DynCap)
  (op bad-ret [x u32] -> cap)
  (op bad-struct-ret [x u32] -> WithCap)
  (op reset [] -> void)
  (oneway one [w WithCap cs (vec cap)]))
(fn Caps-direct-impl [c cap] -> cap c)
(fn Caps-struct-cap-impl [w WithCap] -> WithCap w)
(fn Caps-vec-cap-impl [cs (vec cap)] -> (vec cap) cs)
(fn Caps-nested-vec-impl [vs (vec (vec cap))] -> (vec (vec cap)) vs)
(fn Caps-enum-cap-impl [e EnumCap] -> EnumCap e)
(fn Caps-dyn-impl [d DynCap] -> DynCap d)
(fn Caps-bad-ret-impl [x u32] -> cap (as (as 0 u64) cap))
(fn Caps-bad-struct-ret-impl [x u32] -> WithCap (WithCap (as (as 0 u64) cap) 1))
(fn Caps-reset-impl [] -> void (do))
(fn Caps-one-impl [w WithCap cs (vec cap)] -> void (do))
(fn mk-w [c cap n u32] -> WithCap (WithCap c n))
(fn mk-enum [c cap] -> EnumCap (EnumCap.Has (WithCap c 1)))
(fn mk-vec-cap [] -> (vec cap)
  (let [v (vec-new cap)]
    (do (vec-push! v (as (as 7 u64) cap))
        (vec-push! v (as (as 9 u64) cap))
        v)))
(fn mk-nested-vec [] -> (vec (vec cap))
  (let [outer (vec-new (vec cap))]
    (do
      (vec-push! outer (vec-new cap))
      (vec-push! outer (mk-vec-cap))
      outer)))
(fn mk-dyn [c cap] -> DynCap
  (let [items (vec-new WithCap)]
    (do
      (vec-push! items (WithCap c 2))
      (DynCap items (mk-vec-cap) (mk-enum (as (as 7 u64) cap))))))
(fn w-cap [w WithCap] -> cap (field w c))
(fn d-first-cap [d DynCap] -> cap (field (vec-get (field d items) 0) c))
(fn e-cap [e EnumCap] -> cap (field (match e ((Has w) w) ((Other w) w)) c))
"""


class CapabilityDispatchTests(unittest.TestCase):
    def test_recursive_capability_validation_on_client_paths(self):
        p, t = build_ipc(CAP_SOURCE)

        # Endpoint cap invalid: rejected before any transport call.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-direct", [0, 7])
        self.assertIn("invalid capability", str(cm.exception))
        self.assertEqual(t.calls, [])

        # Direct parameter invalid.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-direct", [5, 0])
        self.assertIn("invalid capability", str(cm.exception))
        self.assertEqual(t.calls, [])

        # Struct field invalid.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-struct-cap", [5, p.call("mk-w", [0, 3])])
        self.assertIn("invalid capability", str(cm.exception))
        self.assertEqual(t.calls, [])

        # Vector element invalid; empty vector is fine.
        t.calls.clear()
        bad_vec = VecValue(VecType(CAP), [7, 0])
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-vec-cap", [5, bad_vec])
        self.assertIn("invalid capability", str(cm.exception))
        self.assertEqual(t.calls, [])
        empty_vec = p.call("Caps-vec-cap", [5, VecValue(VecType(CAP), [])])
        self.assertEqual(len(empty_vec.items), 0)
        self.assertEqual(t.calls[-1], (5, 2, struct.pack("<I", 0)))

        # Nested vector: invalid cap inside inner vector.
        t.calls.clear()
        bad_nested = VecValue(
            VecType(VecType(CAP)),
            [VecValue(VecType(CAP), [7]),
             VecValue(VecType(CAP), [0])],
        )
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-nested-vec", [5, bad_nested])
        self.assertIn("invalid capability", str(cm.exception))
        self.assertEqual(t.calls, [])
        nested = p.call("Caps-nested-vec", [5, p.call("mk-nested-vec", [])])
        self.assertEqual(len(nested.items), 2)
        self.assertEqual(len(nested.items[0].items), 0)
        self.assertEqual(nested.items[1].items, [7, 9])

        # Enum payload capability invalid.
        t.calls.clear()
        bad_enum = EnumValue(EnumType("EnumCap"), "Has",
                             StructValue(StructType("WithCap"), {"c": 0, "n": 1}))
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-enum-cap", [5, bad_enum])
        self.assertIn("invalid capability", str(cm.exception))
        self.assertEqual(t.calls, [])
        ok_enum = p.call("Caps-enum-cap", [5, p.call("mk-enum", [7])])
        self.assertEqual(p.call("e-cap", [ok_enum]), 7)

        # Dynamic struct with vec of structs and enum payload invalid.
        t.calls.clear()
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-dyn", [5, p.call("mk-dyn", [0])])
        self.assertIn("invalid capability", str(cm.exception))
        self.assertEqual(t.calls, [])
        dyn = p.call("Caps-dyn", [5, p.call("mk-dyn", [7])])
        self.assertEqual(p.call("d-first-cap", [dyn]), 7)
        self.assertEqual(p.call("e-cap", [dyn.fields["e"]]), 7)

        # Oneway validates nested caps before dispatch.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-one", [5, p.call("mk-w", [0, 1]),
                                p.call("mk-vec-cap", [])])
        self.assertIn("invalid capability", str(cm.exception))
        self.assertEqual(t.oneway_calls, [])
        p.call("Caps-one", [5, p.call("mk-w", [7, 1]), p.call("mk-vec-cap", [])])
        self.assertEqual(len(t.oneway_calls), 1)
        self.assertEqual(t.oneway_calls[0][:2], (5, 9))

    def test_capability_validation_on_server_dispatch_and_return_paths(self):
        p, t = build_ipc(CAP_SOURCE)

        # Return capability validation: valid direct roundtrip.
        self.assertEqual(p.call("Caps-direct", [5, 7]), 7)
        self.assertEqual(bytes(p.call("Caps-direct-server",
                                      [bytearray(struct.pack("<Q", 9))])),
                         struct.pack("<Q", 9))

        # Invalid capability returned by host reply is rejected by client decode.
        t.reply_override = struct.pack("<Q", 0)
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-direct", [5, 7])
        self.assertIn("invalid capability", str(cm.exception))
        t.reply_override = None

        # Invalid capability returned by impl is rejected before encoding.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-bad-ret-server", [bytearray(struct.pack("<I", 1))])
        self.assertIn("invalid capability", str(cm.exception))
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-bad-struct-ret-server", [bytearray(struct.pack("<I", 1))])
        self.assertIn("invalid capability", str(cm.exception))

        # Server request validation for nested struct/vec/enum/dynamic caps.
        raw_struct_bad = bytearray(struct.pack("<QI", 0, 1))
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-struct-cap-server", [raw_struct_bad])
        self.assertIn("invalid capability", str(cm.exception))

        raw_vec_bad = bytearray(struct.pack("<I", 2) + struct.pack("<QQ", 7, 0))
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-vec-cap-server", [raw_vec_bad])
        self.assertIn("invalid capability", str(cm.exception))

        raw_enum_bad = bytearray(struct.pack("<I", 0) + struct.pack("<QI", 0, 1))
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-enum-cap-server", [raw_enum_bad])
        self.assertIn("invalid capability", str(cm.exception))

        # Dynamic request: items vec contains WithCap(0), then cs vec and enum.
        # Build minimal raw DynCap request using the generated wire layout.
        bad_dyn = bytearray()
        bad_dyn += struct.pack("<I", 1) + struct.pack("<QI", 0, 2)  # items[0]
        bad_dyn += struct.pack("<I", 0)                              # cs empty
        bad_dyn += struct.pack("<I", 0) + struct.pack("<QI", 7, 1)   # enum Has
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-dyn-server", [bad_dyn])
        self.assertIn("invalid capability", str(cm.exception))

        # Dispatch validates too and traps unknown ops.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-dispatch", [1, raw_struct_bad])
        self.assertIn("invalid capability", str(cm.exception))
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Caps-dispatch", [99, bytearray()])
        self.assertIn("unknown interface op", str(cm.exception))

        # No-param void op through client, server, dispatch, and oneway server.
        self.assertIsNone(p.call("Caps-reset", [5]))
        self.assertEqual(t.calls[-1], (5, 8, b""))
        self.assertEqual(bytes(p.call("Caps-reset-server", [bytearray()])), b"")
        self.assertEqual(bytes(p.call("Caps-dispatch", [8, bytearray()])), b"")
        one_req = bytearray(struct.pack("<QI", 7, 1) + struct.pack("<I", 1) + struct.pack("<Q", 9))
        self.assertEqual(bytes(p.call("Caps-one-server", [one_req])), b"")




# ---------------------------------------------------------------------------
# Descriptor v2, metadata, hashes and compatibility
# ---------------------------------------------------------------------------


DESCRIPTOR_SOURCE = """
(module advanced.reflect)
(import dep.one dep.two)
(export helper)
(reflect)

(type Header
  (struct
    [magic u32]
    [kind u8]
    [flags u16]))

(type Pair
  (struct
    [a Header]
    [b (vec u8)]
    [c cap]
    [d str]
    [e bytes]))

(type Choice
  (enum
    [None]
    [One u8]
    [Point Header]
    [List (vec Pair)]))

(type Grid
  (struct
    [rows (vec (vec Header))]))

(interface Service
  (op get [id u32 key str] -> Header)
  (op put [value Pair] -> void)
  (oneway notify [event Choice]))

(fn helper [p Pair] -> Header (field p a))
(fn main [] -> i64 0)
(extern "host.mod" call-host [x Header y (vec Pair)] -> Pair)
"""


class DescriptorV2Tests(unittest.TestCase):
    def test_v2_header_and_full_roundtrip(self):
        p = Program(DESCRIPTOR_SOURCE)
        desc = p.describe()
        raw = p.descriptor_bytes()
        self.assertIsNotNone(raw)
        self.assertEqual(raw[:4], MAGIC)
        self.assertEqual(raw[:4], b"CRDT")
        self.assertEqual(struct.unpack_from("<H", raw, 4)[0], VERSION)
        self.assertEqual(VERSION, 2)
        self.assertEqual(struct.unpack_from("<H", raw, 6)[0], 3)
        self.assertEqual(struct.unpack_from("<Q", raw, 8)[0], desc["schema_hash"])
        self.assertEqual(struct.unpack_from("<I", raw, 16)[0], len(desc["types"]))
        self.assertEqual(struct.unpack_from("<I", raw, 20)[0], len(desc["interfaces"]))
        self.assertEqual(struct.unpack_from("<I", raw, 24)[0], len(desc["functions"]))
        self.assertEqual(fnv1a64(raw[28:]), desc["schema_hash"])

        dec = decode_descriptors(raw)
        self.assertTrue(dec["reflect_enabled"])
        self.assertEqual(dec["schema_hash"], desc["schema_hash"])
        self.assertEqual(dec["types"], desc["types"])
        self.assertEqual(dec["interfaces"], desc["interfaces"])
        self.assertEqual(dec["functions"], desc["functions"])
        self.assertEqual(dec["module"], desc["module"])
        self.assertEqual(dec["imports"], desc["imports"])
        self.assertEqual(dec["exports"], desc["exports"])
        # JSON serializability of describe().
        self.assertIsInstance(json.dumps(desc), str)

        # Deterministic bytes across independent compilations.
        p2 = Program(DESCRIPTOR_SOURCE)
        self.assertEqual(p2.descriptor_bytes(), raw)
        self.assertEqual(p2.describe(), desc)

    def test_compile_time_describe_metadata_and_layout(self):
        p = Program(DESCRIPTOR_SOURCE)
        desc = describe_program(p.checked)
        self.assertEqual(desc["module"], "advanced.reflect")
        self.assertEqual(desc["imports"], ["dep.one", "dep.two"])
        self.assertEqual(desc["exports"], ["helper"])
        self.assertTrue(desc["reflect_enabled"])

        types = {t["name"]: t for t in desc["types"]}
        for prim in ("void", "bool", "i8", "u8", "i16", "u16", "i32", "u32",
                     "i64", "u64", "usize", "f32", "f64", "str", "bytes",
                     "cap", "never"):
            self.assertIn(prim, types)
            self.assertEqual(types[prim]["kind"], "prim")
            self.assertEqual(types[prim]["prim"], prim)
            self.assertNotEqual(types[prim]["id"], 0)

        header = types["struct:Header"]
        self.assertEqual(header["kind"], "struct")
        self.assertEqual(header["size"], 8)
        self.assertEqual(header["align"], 4)
        self.assertEqual([(f["name"], f["offset"]) for f in header["fields"]],
                         [("magic", 0), ("kind", 4), ("flags", 6)])

        pair = types["struct:Pair"]
        self.assertEqual(pair["size"], 40)
        self.assertEqual(pair["align"], 8)
        self.assertEqual([(f["name"], f["offset"]) for f in pair["fields"]],
                         [("a", 0), ("b", 8), ("c", 16), ("d", 24), ("e", 32)])
        self.assertEqual(pair["fields"][0]["type_id"], header["id"])
        self.assertEqual(pair["fields"][1]["type_id"], type_id(VecType(U8)))
        self.assertEqual(pair["fields"][2]["type_id"], types["cap"]["id"])

        choice = types["enum:Choice"]
        self.assertEqual(choice["kind"], "enum")
        self.assertEqual(choice["size"], 16)
        self.assertEqual(choice["align"], 8)
        self.assertEqual([(v["name"], v["has_payload"]) for v in choice["variants"]],
                         [("None", False), ("One", True), ("Point", True), ("List", True)])
        self.assertEqual(choice["variants"][0]["payload_type_id"], 0)
        self.assertEqual(choice["variants"][2]["payload_type_id"], header["id"])

        grid = types["struct:Grid"]
        self.assertEqual(grid["size"], 8)
        self.assertEqual(grid["align"], 8)
        rows_tid = grid["fields"][0]["type_id"]
        rows_entry = next(t for t in desc["types"] if t["id"] == rows_tid)
        self.assertEqual(rows_entry["kind"], "vec")
        self.assertEqual(rows_entry["name"], "vec:vec:struct:Header")

        ifaces = {i["name"]: i for i in desc["interfaces"]}
        svc = ifaces["Service"]
        self.assertEqual([op["name"] for op in svc["ops"]], ["get", "put", "notify"])
        self.assertFalse(svc["ops"][0]["oneway"])
        self.assertTrue(svc["ops"][2]["oneway"])
        self.assertEqual([(p["name"], p["type_id"]) for p in svc["ops"][0]["params"]],
                         [("id", types["u32"]["id"]), ("key", types["str"]["id"])])
        self.assertEqual(svc["ops"][0]["return_type_id"], header["id"])
        self.assertEqual(svc["ops"][2]["return_type_id"], types["void"]["id"])
        self.assertEqual(svc["schema_hash"], interface_schema_hash_from_desc(desc, "Service"))

        fns = {f["name"]: f for f in desc["functions"]}
        self.assertEqual([f["name"] for f in desc["functions"]],
                         ["call-host", "helper", "main"])
        self.assertTrue(fns["call-host"]["extern"])
        self.assertEqual(fns["call-host"]["module"], "host.mod")
        self.assertFalse(fns["helper"]["extern"])
        self.assertEqual(fns["helper"]["return_type_id"], header["id"])

        # Recursive by-value types are rejected during layout description.
        rec = Program("(type Node (struct [next Node]))")
        with self.assertRaises(DescriptorError):
            rec.describe()

    def test_schema_and_interface_hashes_are_deterministic_and_sensitive(self):
        a = Program(DESCRIPTOR_SOURCE)
        b = Program(DESCRIPTOR_SOURCE)
        da, db = a.describe(), b.describe()
        self.assertEqual(da["schema_hash"], db["schema_hash"])
        self.assertEqual(interface_schema_hash_from_desc(da, "Service"),
                         interface_schema_hash_from_desc(db, "Service"))
        self.assertTrue(schema_compatible(da, db))
        self.assertTrue(interface_compatible(da, db, "Service"))
        self.assertFalse(interface_compatible(da, db, "Missing"))
        self.assertIsNone(interface_schema_hash_from_desc(da, "Missing"))
        self.assertIsNone(interface_schema_hash_from_desc({}, "Service"))

        dec_a = decode_descriptors(a.descriptor_bytes())
        self.assertTrue(schema_compatible(da, dec_a))
        self.assertTrue(interface_compatible(da, dec_a, "Service"))
        self.assertEqual(interface_schema_hash_from_desc(dec_a, "Service"),
                         interface_schema_hash_from_desc(da, "Service"))

        # Function body changes do not affect metadata hashes.
        body_changed = Program(DESCRIPTOR_SOURCE.replace(
            "(fn helper [p Pair] -> Header (field p a))",
            "(fn helper [p Pair] -> Header (Header 1 2 3))"))
        self.assertEqual(body_changed.describe()["schema_hash"], da["schema_hash"])

        # Function signature changes alter the overall schema hash.
        fn_changed = Program(DESCRIPTOR_SOURCE.replace(
            "(fn main [] -> i64 0)", "(fn main [] -> u64 0)"))
        dc = fn_changed.describe()
        self.assertNotEqual(dc["schema_hash"], da["schema_hash"])
        self.assertEqual(interface_schema_hash_from_desc(dc, "Service"),
                         interface_schema_hash_from_desc(da, "Service"))

        # Struct layout/field changes alter overall schema hash.
        layout_changed = Program(DESCRIPTOR_SOURCE.replace(
            "[kind u8]", "[kind u16]"))
        self.assertNotEqual(layout_changed.describe()["schema_hash"], da["schema_hash"])

        # Enum variant changes alter overall schema hash.
        enum_changed = Program(DESCRIPTOR_SOURCE.replace("[One u8]", "[One u32]"))
        self.assertNotEqual(enum_changed.describe()["schema_hash"], da["schema_hash"])

        # Interface signature/oneway/param-name/op-order changes alter both hashes.
        sig_changed = Program(DESCRIPTOR_SOURCE.replace(
            "(op get [id u32 key str] -> Header)", "(op get [id u64 key str] -> Header)"))
        ds = sig_changed.describe()
        self.assertNotEqual(ds["schema_hash"], da["schema_hash"])
        self.assertFalse(interface_compatible(da, ds, "Service"))
        self.assertNotEqual(interface_schema_hash_from_desc(da, "Service"),
                            interface_schema_hash_from_desc(ds, "Service"))

        oneway_changed = Program(DESCRIPTOR_SOURCE.replace(
            "(oneway notify [event Choice])", "(op notify [event Choice] -> void)"))
        dow = oneway_changed.describe()
        self.assertNotEqual(interface_schema_hash_from_desc(dow, "Service"),
                            interface_schema_hash_from_desc(da, "Service"))

        param_name_changed = Program(DESCRIPTOR_SOURCE.replace(
            "(op put [value Pair] -> void)", "(op put [v Pair] -> void)"))
        dp = param_name_changed.describe()
        self.assertNotEqual(interface_schema_hash_from_desc(dp, "Service"),
                            interface_schema_hash_from_desc(da, "Service"))

        op_order_changed = Program(DESCRIPTOR_SOURCE.replace(
            "  (op get [id u32 key str] -> Header)\n  (op put [value Pair] -> void)",
            "  (op put [value Pair] -> void)\n  (op get [id u32 key str] -> Header)"))
        do = op_order_changed.describe()
        self.assertNotEqual(interface_schema_hash_from_desc(do, "Service"),
                            interface_schema_hash_from_desc(da, "Service"))

        # Adding an unrelated interface changes the schema hash but leaves
        # Service's interface hash stable.
        extra_iface = Program(DESCRIPTOR_SOURCE + """
        (interface Extra (op ping [] -> u32))
        """)
        de = extra_iface.describe()
        self.assertNotEqual(de["schema_hash"], da["schema_hash"])
        self.assertEqual(interface_schema_hash_from_desc(de, "Service"),
                         interface_schema_hash_from_desc(da, "Service"))
        self.assertTrue(interface_compatible(da, de, "Service"))

        # Changing an extern's module name changes the schema hash.
        ext_changed = Program(DESCRIPTOR_SOURCE.replace('"host.mod"', '"other.mod"'))
        self.assertNotEqual(ext_changed.describe()["schema_hash"], da["schema_hash"])

    def test_non_reflect_program_describes_without_descriptor_bytes(self):
        p = Program("(module plain) (fn f [] -> i64 1)")
        self.assertFalse(p.reflect_enabled)
        self.assertIsNone(p.descriptor_bytes())
        desc = p.describe()
        self.assertFalse(desc["reflect_enabled"])
        self.assertNotEqual(desc["schema_hash"], 0)
        self.assertEqual(desc["interfaces"], [])
        # Direct encoding still produces a valid blob; reflect=0, metadata=1.
        raw = encode_descriptors(p.checked)
        self.assertEqual(struct.unpack_from("<H", raw, 6)[0], 2)
        dec = decode_descriptors(raw)
        self.assertFalse(dec["reflect_enabled"])
        self.assertEqual(dec["module"], "plain")
        self.assertEqual(dec["schema_hash"], desc["schema_hash"])
        # A program with no module metadata keeps flags=0.
        raw_plain = encode_descriptors(Program("(fn f [] -> i64 1)").checked)
        self.assertEqual(struct.unpack_from("<H", raw_plain, 6)[0], 0)
        dec_plain = decode_descriptors(raw_plain)
        self.assertIsNone(dec_plain["module"])
        self.assertEqual(dec_plain["imports"], [])
        self.assertEqual(dec_plain["exports"], [])


# ---------------------------------------------------------------------------
# Descriptor binary validation using hand-built malformed blobs
# ---------------------------------------------------------------------------


def _u8(v):
    return bytes([v & 0xFF])


def _u16(v):
    return struct.pack("<H", v & 0xFFFF)


def _u32(v):
    return struct.pack("<I", v & 0xFFFFFFFF)


def _u64(v):
    return struct.pack("<Q", v & 0xFFFFFFFFFFFFFFFF)


def _s(x):
    b = x if isinstance(x, bytes) else x.encode("utf-8")
    return _u32(len(b)) + b


def _prim(tid, name="u8", size=1, align=1, prim=6):
    return _u32(tid) + _s(name) + _u8(0) + _u32(size) + _u32(align) + _u8(prim)


def _struct(tid, name, fields, size=0, align=1):
    body = _u32(len(fields))
    for fname, ftid, off in fields:
        body += _s(fname) + _u32(ftid) + _u32(off)
    return _u32(tid) + _s(name) + _u8(1) + _u32(size) + _u32(align) + body


def _enum(tid, name, variants, size=4, align=4):
    body = _u32(len(variants))
    for vname, has_payload, ptid in variants:
        body += _s(vname) + _u8(has_payload) + _u32(ptid)
    return _u32(tid) + _s(name) + _u8(2) + _u32(size) + _u32(align) + body


def _vec(tid, name, elem_tid, size=8, align=8):
    return _u32(tid) + _s(name) + _u8(3) + _u32(size) + _u32(align) + _u32(elem_tid)


def _op(name, flags, params, ret):
    body = _s(name) + _u8(flags) + _u32(len(params))
    for pname, ptid in params:
        body += _s(pname) + _u32(ptid)
    return body + _u32(ret)


def _iface_entry(name, ops, hash_override=None, types_bytes=b""):
    ops_bytes = b"".join(ops)
    body = types_bytes + _s(name) + _u32(len(ops)) + ops_bytes
    h = fnv1a64(body) if hash_override is None else hash_override
    return _s(name) + _u64(h) + _u32(len(ops)) + ops_bytes


def _fn_entry(name, flags, params, ret, module=None):
    body = _s(name) + _u8(flags) + _u32(len(params))
    for pname, ptid in params:
        body += _s(pname) + _u32(ptid)
    body += _u32(ret)
    if flags & 1:
        body += _s(module or "")
    return body


def _blob(types=(), ifaces=(), fns=(), version=VERSION, flags=1, counts=None):
    payload = b"".join(types) + b"".join(ifaces) + b"".join(fns)
    if counts is None:
        counts = (len(types), len(ifaces), len(fns))
    return (MAGIC + _u16(version) + _u16(flags) + _u64(fnv1a64(payload))
            + _u32(counts[0]) + _u32(counts[1]) + _u32(counts[2]) + payload)


class DescriptorValidationTests(unittest.TestCase):
    def test_hand_built_valid_blob(self):
        types = [_prim(1), _struct(2, "S", [("x", 1, 0)]),
                 _enum(3, "E", [("A", 0, 0), ("B", 1, 1)]),
                 _vec(4, "V", 2)]
        types_bytes = b"".join(types)
        raw = _blob(
            types=types,
            ifaces=[_iface_entry("I", [_op("f", 0, [("x", 2)], 3)],
                                 types_bytes=types_bytes)],
            fns=[_fn_entry("ext", 1, [("x", 1)], 2, "mod"),
                 _fn_entry("fn", 0, [], 1)],
        )
        dec = decode_descriptors(raw)
        self.assertEqual(dec["schema_hash"], fnv1a64(raw[28:]))
        self.assertEqual([t["kind"] for t in dec["types"]],
                         ["prim", "struct", "enum", "vec"])
        self.assertEqual(dec["interfaces"][0]["ops"][0]["params"][0]["type_id"], 2)
        self.assertEqual(dec["functions"][0]["module"], "mod")

        # Boundary string length is accepted.
        raw_max_str = _blob(types=[_prim(1, name="a" * MAX_STRING)])
        self.assertEqual(len(decode_descriptors(raw_max_str)["types"][0]["name"]),
                         MAX_STRING)

    def test_magic_version_header_truncation_and_tampering(self):
        data = Program(DESCRIPTOR_SOURCE).descriptor_bytes()
        with self.assertRaises(DescriptorError):
            decode_descriptors(b"")
        for n in (1, 4, 10, 27):
            with self.subTest(short=n):
                with self.assertRaises(DescriptorError):
                    decode_descriptors(data[:n])
        with self.assertRaises(DescriptorError):
            decode_descriptors(b"BAD!" + data[4:])
        for version in (0, 1, 3, 0xFFFF):
            with self.subTest(version=version):
                bad = bytearray(data)
                bad[4:6] = _u16(version)
                with self.assertRaises(DescriptorError) as cm:
                    decode_descriptors(bytes(bad))
                self.assertIn("version", str(cm.exception).lower())
        # Tamper payload, header schema hash, and trailing data.
        for offset in (-1, 28, 8):
            with self.subTest(offset=offset):
                bad = bytearray(data)
                bad[offset] ^= 0x01
                with self.assertRaises(DescriptorError):
                    decode_descriptors(bytes(bad))
        with self.assertRaises(DescriptorError) as cm:
            decode_descriptors(data + b"\x00")
        self.assertIn("hash", str(cm.exception).lower())

        # Trailing bytes with a recomputed payload hash hit the trailing check.
        payload = _prim(1) + b"\x00"
        raw_trailing = (MAGIC + _u16(VERSION) + _u16(1) + _u64(fnv1a64(payload))
                        + _u32(1) + _u32(0) + _u32(0) + payload)
        with self.assertRaises(DescriptorError) as cm:
            decode_descriptors(raw_trailing)
        self.assertIn("trailing", str(cm.exception).lower())

        # Truncated body with a recomputed hash reaches the bounds checks.
        full = _prim(1)
        short_payload = full[:-1]
        raw_trunc = (MAGIC + _u16(VERSION) + _u16(1) + _u64(fnv1a64(short_payload))
                     + _u32(1) + _u32(0) + _u32(0) + short_payload)
        with self.assertRaises(DescriptorError) as cm:
            decode_descriptors(raw_trunc)
        self.assertIn("truncated", str(cm.exception).lower())

    def test_count_bounds_and_malformed_type_entries(self):
        valid_type = _prim(1)
        # Counts over MAX_* are rejected before payload hashing.
        for pos, value in ((16, MAX_TYPES + 1), (20, MAX_INTERFACES + 1),
                           (24, MAX_FUNCTIONS + 1)):
            with self.subTest(pos=pos, value=value):
                bad = bytearray(_blob(types=[valid_type]))
                bad[pos:pos + 4] = _u32(value)
                with self.assertRaises(DescriptorError) as cm:
                    decode_descriptors(bytes(bad))
                self.assertIn("count exceeds bounds", str(cm.exception).lower())

        cases = [
            ("id zero", [_prim(0)]),
            ("duplicate id", [_prim(1), _prim(1)]),
            ("unknown kind", [_u32(1) + _s("X") + _u8(9) + _u32(0) + _u32(1)]),
            ("bad prim code", [_prim(1, prim=17)]),
            ("struct too many fields",
             [_u32(1) + _s("S") + _u8(1) + _u32(0) + _u32(1) + _u32(MAX_MEMBERS + 1)]),
            ("enum too many variants",
             [_u32(1) + _s("E") + _u8(2) + _u32(0) + _u32(1) + _u32(MAX_MEMBERS + 1)]),
            ("bad enum payload flag", [_enum(1, "E", [("A", 2, 0)])]),
            ("string too long", [_u32(1) + _u32(MAX_STRING + 1) + b"x"]),
            ("invalid utf8", [_u32(1) + _u32(1) + b"\xff"]),
            ("truncated string", [_u32(1) + _u32(5) + b"ab"]),
        ]
        for label, types in cases:
            with self.subTest(label=label):
                with self.assertRaises(DescriptorError):
                    decode_descriptors(_blob(types=types))

    def test_unknown_type_references_rejected(self):
        cases = [
            ("struct field", [_prim(1), _struct(2, "S", [("x", 999, 0)])], [], []),
            ("enum payload", [_prim(1), _enum(2, "E", [("A", 1, 999)])], [], []),
            ("vec elem", [_prim(1), _vec(2, "V", 999)], [], []),
            ("iface param", [_prim(1)],
             [_iface_entry("I", [_op("f", 0, [("x", 999)], 1)],
                           types_bytes=_prim(1))], []),
            ("iface return", [_prim(1)],
             [_iface_entry("I", [_op("f", 0, [], 999)],
                           types_bytes=_prim(1))], []),
            ("fn param", [_prim(1)], [], [_fn_entry("f", 0, [("x", 999)], 1)]),
            ("fn return", [_prim(1)], [], [_fn_entry("f", 0, [], 999)]),
            ("extern module string truncated",
             [_prim(1)], [], [_fn_entry("e", 1, [], 1, "m")[:-1]]),
        ]
        for label, types, ifaces, fns in cases:
            with self.subTest(label=label):
                with self.assertRaises(DescriptorError):
                    decode_descriptors(_blob(types=types, ifaces=ifaces, fns=fns))

    def test_interface_and_function_validation(self):
        prim = _prim(1)
        # Interface hash mismatch with recomputed overall payload hash.
        bad_hash = _blob(types=[prim],
                         ifaces=[_iface_entry("I", [], hash_override=0,
                                              types_bytes=prim)])
        with self.assertRaises(DescriptorError) as cm:
            decode_descriptors(bad_hash)
        self.assertIn("interface schema hash", str(cm.exception).lower())

        # Invalid flags and oversized member counts.
        cases = [
            ("unknown descriptor flags",
             _blob(types=[prim], flags=4)),
            ("iface op flags",
             _blob(types=[prim], ifaces=[_iface_entry("I", [_op("f", 2, [], 1)], types_bytes=prim)])),
            ("iface nops too many",
             _blob(types=[prim],
                   ifaces=[_s("I") + _u64(0) + _u32(MAX_MEMBERS + 1)])),
            ("iface nparams too many",
             _blob(types=[prim],
                   ifaces=[_s("I") + _u64(0) + _u32(1) + _s("f") + _u8(0)
                           + _u32(MAX_MEMBERS + 1)])),
            ("fn flags",
             _blob(types=[prim], fns=[_fn_entry("f", 2, [], 1)])),
            ("fn nparams too many",
             _blob(types=[prim],
                   fns=[_s("f") + _u8(0) + _u32(MAX_MEMBERS + 1)])),
            ("bad iface name utf8",
             _blob(types=[prim], ifaces=[_u32(1) + b"\xff"])),
        ]
        for label, raw in cases:
            with self.subTest(label=label):
                with self.assertRaises(DescriptorError):
                    decode_descriptors(raw)


# ---------------------------------------------------------------------------
# C bridge header
# ---------------------------------------------------------------------------


def _extract_header_descriptor_bytes(header, prefix):
    pat = rf"static const unsigned char {re.escape(prefix)}_cardinal_types\[\][^{{]*\{{(.*?)\}};"
    m = re.search(pat, header, re.S)
    if not m:
        raise AssertionError("descriptor array not found in generated header")
    return bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", m.group(1)))


class CBridgeTests(unittest.TestCase):
    def test_header_constants_and_descriptor_bytes_match_program(self):
        p = Program(DESCRIPTOR_SOURCE)
        desc = p.describe()
        raw = p.descriptor_bytes()
        header = generate_header(DESCRIPTOR_SOURCE, prefix="demo")

        self.assertIn("#ifndef CARDINAL_DEMO_DESCRIPTOR_H", header)
        self.assertIn("#define CARDINAL_DEMO_DESCRIPTOR_H", header)
        m = re.search(r"#define DEMO_SCHEMA_HASH 0x([0-9a-f]{16})ULL", header)
        self.assertIsNotNone(m)
        self.assertEqual(int(m.group(1), 16), desc["schema_hash"])

        svc = desc["interfaces"][0]
        m = re.search(r"#define DEMO_IFACE_SERVICE_HASH 0x([0-9a-f]{16})ULL", header)
        self.assertIsNotNone(m)
        self.assertEqual(int(m.group(1), 16), svc["schema_hash"])
        self.assertIn("#define DEMO_IFACE_SERVICE_OPS 3", header)
        for idx, op in enumerate(svc["ops"]):
            self.assertIn(f"#define DEMO_IFACE_SERVICE_OP_{op['name'].upper()} {idx}", header)
        self.assertIn("section(\".cardinal_types\")", header)
        self.assertIn("static const size_t demo_cardinal_types_len",
                      header)
        self.assertEqual(_extract_header_descriptor_bytes(header, "demo"), raw)

        # Default prefix and prefix sanitization.
        default_header = generate_header(DESCRIPTOR_SOURCE)
        self.assertIn("#define CARDINAL_SCHEMA_HASH", default_header)
        self.assertEqual(_extract_header_descriptor_bytes(default_header, "cardinal"), raw)
        sanitized = generate_header(DESCRIPTOR_SOURCE, prefix="my-prefix")
        self.assertIn("#ifndef CARDINAL_MY_PREFIX_DESCRIPTOR_H", sanitized)
        self.assertIn("#define MY_PREFIX_SCHEMA_HASH", sanitized)
        self.assertEqual(_extract_header_descriptor_bytes(sanitized, "my_prefix"), raw)

    def test_split_header_and_source_avoid_duplicate_descriptor_blobs(self):
        raw = Program(DESCRIPTOR_SOURCE).descriptor_bytes()
        header = generate_header(DESCRIPTOR_SOURCE, prefix="demo", include_definition=False)
        source = generate_source(DESCRIPTOR_SOURCE, prefix="demo")
        self.assertIn("extern const unsigned char demo_cardinal_types[];", header)
        self.assertIn("extern const size_t demo_cardinal_types_len;", header)
        self.assertNotIn("static const unsigned char", header)
        self.assertIn("const unsigned char demo_cardinal_types[]", source)
        self.assertNotIn("static const unsigned char", source)
        self.assertIn("const size_t demo_cardinal_types_len", source)
        m = re.search(r"const unsigned char demo_cardinal_types\[\][^{]*\{(.*?)\};", source, re.S)
        self.assertIsNotNone(m)
        self.assertEqual(bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", m.group(1))), raw)

        # CLI writes both files and the header contains declarations only.
        with tempfile.TemporaryDirectory() as td:
            cardl = os.path.join(td, "mod.cardl")
            hdr = os.path.join(td, "demo.h")
            src = os.path.join(td, "demo.c")
            with open(cardl, "w", encoding="utf-8") as f:
                f.write(DESCRIPTOR_SOURCE)
            r = subprocess.run(
                [sys.executable, os.path.join(TOOLS_DIR, "c_bridge.py"),
                 cardl, "--header", hdr, "--source", src, "--prefix", "demo"],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            with open(hdr, encoding="utf-8") as f:
                self.assertIn("extern const unsigned char demo_cardinal_types[];", f.read())
            with open(src, encoding="utf-8") as f:
                self.assertIn("const unsigned char demo_cardinal_types[]", f.read())

        clang = shutil.which("clang")
        if clang is not None:
            with tempfile.TemporaryDirectory() as td:
                hp = os.path.join(td, "demo.h")
                sp = os.path.join(td, "demo.c")
                a = os.path.join(td, "a.c")
                b = os.path.join(td, "b.c")
                with open(hp, "w", encoding="utf-8") as f:
                    f.write(header)
                with open(sp, "w", encoding="utf-8") as f:
                    f.write(source)
                with open(a, "w", encoding="utf-8") as f:
                    f.write('#include "demo.h"\nsize_t a_len(void) { return demo_cardinal_types_len; }\n')
                with open(b, "w", encoding="utf-8") as f:
                    f.write('#include "demo.h"\n#include <stddef.h>\nsize_t a_len(void);\n'
                            'int main(void) { return (a_len() == demo_cardinal_types_len'
                            ' && DEMO_SCHEMA_HASH != 0) ? 0 : 1; }\n')
                objs = []
                for i, srcp in enumerate((sp, a, b)):
                    op = os.path.join(td, f"o{i}.o")
                    rr = subprocess.run([clang, "-c", srcp, "-o", op],
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                    self.assertEqual(rr.returncode, 0, rr.stderr)
                    objs.append(op)
                exe = os.path.join(td, "check")
                rr = subprocess.run([clang, *objs, "-o", exe],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                self.assertEqual(rr.returncode, 0, rr.stderr)
                rr = subprocess.run([exe], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                self.assertEqual(rr.returncode, 0, rr.stderr)
                objdump = shutil.which("objdump")
                if objdump is not None:
                    for obj in objs[1:]:
                        r2 = subprocess.run([objdump, "-h", obj],
                                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                        if r2.returncode == 0:
                            self.assertNotIn(".cardinal_types", r2.stdout)

    def test_missing_reflect_is_an_error(self):
        with self.assertRaises(ValueError) as cm:
            generate_header("(module m) (fn f [] -> i64 0)")
        self.assertIn("reflect", str(cm.exception).lower())

        # CLI surfaces the same error with a non-zero exit code.
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "plain.cardl")
            hdr = os.path.join(td, "out.h")
            with open(src, "w", encoding="utf-8") as f:
                f.write("(module m) (fn f [] -> i64 0)")
            r = subprocess.run(
                [sys.executable, os.path.join(TOOLS_DIR, "c_bridge.py"),
                 src, "--header", hdr],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("reflect", r.stderr.lower())
            self.assertFalse(os.path.exists(hdr))

    def test_generated_header_compiles_and_lands_in_section(self):
        clang = shutil.which("clang")
        if clang is None:
            self.skipTest("clang not available")
        header = generate_header(DESCRIPTOR_SOURCE, prefix="demo")
        with tempfile.TemporaryDirectory() as td:
            hp = os.path.join(td, "demo.h")
            cp = os.path.join(td, "use.c")
            op = os.path.join(td, "use.o")
            with open(hp, "w", encoding="utf-8") as f:
                f.write(header)
            with open(cp, "w", encoding="utf-8") as f:
                f.write(
                    '#include "demo.h"\n'
                    "int use_header(void) {\n"
                    "  return (int)demo_cardinal_types_len\n"
                    "      + (int)(DEMO_SCHEMA_HASH != 0)\n"
                    "      + (int)(DEMO_IFACE_SERVICE_OPS == 3);\n"
                    "}\n"
                )
            r = subprocess.run([clang, "-c", cp, "-o", op],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                               text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertTrue(os.path.exists(op))
            objdump = shutil.which("objdump")
            if objdump is not None:
                r2 = subprocess.run([objdump, "-h", op],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    text=True)
                if r2.returncode == 0:
                    self.assertIn(".cardinal_types", r2.stdout)


# ---------------------------------------------------------------------------
# Language additions: cap, panic, bitcasts, set-field!
# ---------------------------------------------------------------------------


class LanguageFeatureTests(unittest.TestCase):
    def test_cap_type_casts_and_equality(self):
        src = """
        (type Holder (struct [c cap] [n u32]))
        (fn cap-eq [a cap b cap] -> bool (== a b))
        (fn cap-ne [a cap b cap] -> bool (!= a b))
        (fn cap-round [a cap] -> cap (as (as a u64) cap))
        (fn cap-to-u64 [a cap] -> u64 (as a u64))
        (fn u64-to-cap [x u64] -> cap (as x cap))
        (fn field-eq [h Holder c cap] -> bool (== (field h c) c))
        (fn cap-var [a cap b cap] -> cap
          (do (var c cap a) (set! c b) c))
        (fn mk-holder [c cap] -> Holder (Holder c 3))
        (fn holder-cap [h Holder] -> cap (field h c))
        (fn choose-cap [a cap b cap] -> cap (if (== a b) a b))
        """
        p = Program(src)
        self.assertTrue(p.call("cap-eq", [5, 5]))
        self.assertFalse(p.call("cap-eq", [5, 6]))
        self.assertTrue(p.call("cap-ne", [5, 6]))
        self.assertFalse(p.call("cap-ne", [5, 5]))
        self.assertEqual(p.call("cap-round", [7]), 7)
        self.assertEqual(p.call("cap-to-u64", [9]), 9)
        self.assertEqual(p.call("u64-to-cap", [18446744073709551615]),
                         18446744073709551615)
        h = p.call("mk-holder", [7])
        self.assertTrue(p.call("field-eq", [h, 7]))
        self.assertFalse(p.call("field-eq", [h, 8]))
        self.assertEqual(p.call("cap-var", [1, 2]), 2)
        self.assertEqual(p.call("holder-cap", [h]), 7)
        self.assertEqual(p.call("choose-cap", [5, 5]), 5)
        self.assertEqual(p.call("choose-cap", [5, 6]), 6)

        bad_casts = [
            "(fn f [c cap] -> i64 (as c i64))",
            "(fn f [c cap] -> u32 (as c u32))",
            "(fn f [c cap] -> f64 (as c f64))",
            "(fn f [x u32] -> cap (as x cap))",
            "(fn f [x i64] -> cap (as x cap))",
            "(fn f [x f64] -> cap (as x cap))",
        ]
        for src_bad in bad_casts:
            with self.subTest(src=src_bad):
                assert_type_error(self, src_bad, "cannot cast")

        bad_ops = [
            "(fn f [a cap b cap] -> cap (+ a b))",
            "(fn f [a cap] -> cap (- a))",
            "(fn f [a cap b cap] -> bool (< a b))",
            "(fn f [a cap b cap] -> bool (<= a b))",
            "(fn f [a cap b cap] -> cap (& a b))",
            "(fn f [a cap b cap] -> cap (<< a b))",
            "(fn f [a cap] -> i64 (+ (as a u64) 1))",
        ]
        for src_bad in bad_ops[:-1]:
            with self.subTest(src=src_bad):
                assert_type_error(self, src_bad)
        assert_type_error(self, bad_ops[-1], "expected i64")
        assert_type_error(self, "(type cap (struct [x i64]))", "reserved")

    def test_panic_builtin_and_never_typing(self):
        src = """
        (fn fail [m str] -> i64 (panic m))
        (fn guarded [x i64] -> i64 (if (== x 0) (panic "zero") x))
        (fn choose [b bool] -> i64 (cond (b (panic "true")) (else 7)))
        (fn void-fail [] -> void (panic "void boom"))
        (fn match-panic [x i64] -> i64
          (match x
            (0 (panic "matched"))
            (_ x)))
        """
        p = Program(src)
        self.assertEqual(p.call("guarded", [3]), 3)
        self.assertEqual(p.call("choose", [False]), 7)
        self.assertEqual(p.call("match-panic", [4]), 4)
        for fn, args, msg in [
            ("fail", ["boom"], "boom"),
            ("guarded", [0], "zero"),
            ("choose", [True], "true"),
            ("void-fail", [], "void boom"),
            ("match-panic", [0], "matched"),
        ]:
            with self.subTest(fn=fn):
                with self.assertRaises(RuntimeError_) as cm:
                    p.call(fn, args)
                self.assertEqual(str(cm.exception), msg)

        for bad in ("(fn f [] -> void (panic))",
                    '(fn f [] -> void (panic "a" "b"))',
                    "(fn f [] -> void (panic 1))"):
            with self.subTest(src=bad):
                assert_type_error(self, bad)

    def test_float_bitcast_builtins(self):
        src = """
        (fn f32-one [] -> u32 (f32-bits 1.0))
        (fn f32-negzero [] -> u32 (f32-bits -0.0))
        (fn f32-inf [] -> u32 (f32-bits (bits-f32 2139095040)))
        (fn f32-from [x u32] -> f32 (bits-f32 x))
        (fn f32-to [x f32] -> u32 (f32-bits x))
        (fn f64-one [] -> u64 (f64-bits 1.0))
        (fn f64-negzero [] -> u64 (f64-bits -0.0))
        (fn f64-inf [] -> u64 (f64-bits (bits-f64 9218868437227405312)))
        (fn f64-from [x u64] -> f64 (bits-f64 x))
        (fn f64-to [x f64] -> u64 (f64-bits x))
        (fn f64-point-one [] -> u64 (f64-bits 0.1))
        (fn f32-literal-bits [] -> u32 (f32-to 0.1))
        (type FHold (struct [f f32]))
        (fn echo-f32 [v f32] -> f32 v)
        (fn f32-roundtrip-bits [x u32] -> u32 (f32-bits (bits-f32 x)))
        (fn f32-snan-through [x u32] -> u32
          (let [p (FHold (bits-f32 x))]
            (let [v (vec-new f32)]
              (do
                (vec-push! v (field p f))
                (f32-bits (echo-f32 (as (vec-get v 0) f32)))))))
        (fn f64-roundtrip-bits [x u64] -> u64 (f64-bits (bits-f64 x)))
        """
        p = Program(src)
        self.assertEqual(p.call("f32-one"), 0x3F800000)
        self.assertEqual(p.call("f32-negzero"), 0x80000000)
        self.assertEqual(p.call("f32-inf"), 0x7F800000)
        self.assertEqual(p.call("f32-from", [0x3F800000]), 1.0)
        neg0 = p.call("f32-from", [0x80000000])
        self.assertEqual(neg0, 0.0)
        self.assertEqual(math.copysign(1.0, neg0), -1.0)
        inf = p.call("f32-from", [0x7F800000])
        self.assertTrue(math.isinf(inf))
        self.assertEqual(p.call("f32-to", [1.0]), 0x3F800000)
        self.assertEqual(p.call("f32-to", [-0.0]), 0x80000000)
        self.assertEqual(p.call("f32-to", [0.5]), 0x3F000000)

        self.assertEqual(p.call("f64-one"), 0x3FF0000000000000)
        self.assertEqual(p.call("f64-negzero"), 0x8000000000000000)
        self.assertEqual(p.call("f64-inf"), 0x7FF0000000000000)
        self.assertEqual(p.call("f64-from", [0x3FF0000000000000]), 1.0)
        neg0d = p.call("f64-from", [0x8000000000000000])
        self.assertEqual(math.copysign(1.0, neg0d), -1.0)
        infd = p.call("f64-from", [0x7FF0000000000000])
        self.assertTrue(math.isinf(infd))
        self.assertEqual(p.call("f64-to", [0.1]),
                         struct.unpack("<Q", struct.pack("<d", 0.1))[0])
        self.assertEqual(p.call("f64-point-one"),
                         struct.unpack("<Q", struct.pack("<d", 0.1))[0])
        self.assertEqual(p.call("f32-literal-bits"),
                         struct.unpack("<I", struct.pack("<f", 0.1))[0])
        # Signaling/quiet NaN payloads survive f32/f64 bitcasts and value flow.
        for bits in (0x7F800001, 0xFF800001, 0x7FC00001, 0xFFFFFFFF):
            with self.subTest(f32_nan_bits=hex(bits)):
                self.assertEqual(p.call("f32-roundtrip-bits", [bits]), bits)
                self.assertEqual(p.call("f32-snan-through", [bits]), bits)
        for bits in (0x7FF0000000000001, 0xFFF0000000000001, 0x7FF8000000000001):
            with self.subTest(f64_nan_bits=hex(bits)):
                self.assertEqual(p.call("f64-roundtrip-bits", [bits]), bits)

        bad_sources = [
            "(fn f [] -> u32 (f32-bits (as 1.0 f64)))",
            "(fn f [] -> u64 (f64-bits (as 1.0 f32)))",
            "(fn f [] -> f32 (bits-f32 (as 1 u64)))",
            "(fn f [] -> f64 (bits-f64 (as 1 u32)))",
            "(fn f [] -> u32 (f32-bits true))",
            "(fn f [] -> f32 (bits-f32 true))",
            "(fn f [] -> u32 (f32-bits))",
            "(fn f [] -> u32 (f32-bits 1.0 2.0))",
            "(fn f [] -> i64 (f32-bits 1.0))",
            "(fn f [] -> f32 (f64-bits 1.0))",
        ]
        for src_bad in bad_sources:
            with self.subTest(src=src_bad):
                assert_type_error(self, src_bad)

    def test_set_field_mutation_and_errors(self):
        src = """
        (type Point (struct [x i64] [y i64]))
        (type Line (struct [a Point] [b Point]))
        (fn mutate [(mut p Point)] -> Point
          (do (set-field! p x 11)
              (set-field! p y -5)
              p))
        (fn mutate-nested [(mut l Line)] -> Line
          (do (set-field! (field l a) x 42) l))
        (fn bump-nested [(mut l Line)] -> void
          (set-field! (field l a) y (+ (field (field l a) y) 1)))
        (fn set-param [(mut p Point)] -> void (set-field! p x 3))
        (fn rebind-param [(mut p Point) q Point] -> void (set! p q))
        (fn mutate-let [] -> i64
          (do
            (var p Point (Point 1 2))
            (set-field! p x 100)
            (+ (field p x) (field p y))))
        (fn copy-on-read [] -> i64
          (do
            (var p Point (Point 1 2))
            (let [q p]
              (do
                (set-field! p x 9)
                (field q x)))))
        (fn copy-on-assign [] -> i64
          (do
            (var p Point (Point 1 2))
            (var q Point (Point 0 0))
            (set! q p)
            (set-field! p x 7)
            (field q x)))
        (fn nested-copy [] -> i64
          (do
            (var l Line (Line (Point 1 2) (Point 3 4)))
            (let [l2 l]
              (do
                (set-field! (field l a) x 99)
                (field (field l2 a) x)))))
        (fn vec-copy [] -> i64
          (do
            (var v (vec Point) (vec-new Point))
            (vec-push! v (Point 5 6))
            (var p Point (vec-get v 0))
            (set-field! p x 77)
            (field (vec-get v 0) x)))
        (fn mk-line [] -> Line (Line (Point 1 2) (Point 3 4)))
        (fn set-returns-void [(mut p Point)] -> void (set-field! p x 3))
        (fn call-mut [] -> i64
          (do
            (var p Point (Point 1 2))
            (set-param p)
            (field p x)))
        (fn call-mut-nested [] -> i64
          (do
            (var l Line (Line (Point 1 2) (Point 3 4)))
            (bump-nested l)
            (field (field l a) y)))
        (fn call-mut-field [] -> i64
          (do
            (var l Line (Line (Point 1 2) (Point 3 4)))
            (set-param (field l a))
            (field (field l a) x)))
        (fn rebind [] -> i64
          (do
            (var p Point (Point 1 2))
            (rebind-param p (Point 8 9))
            (field p x)))
        """
        p = Program(src)
        pt = p.call("mutate", [StructValue(StructType("Point"), {"x": 1, "y": 2})])
        self.assertEqual((pt.fields["x"], pt.fields["y"]), (11, -5))
        line = p.call("mutate-nested", [p.call("mk-line", [])])
        self.assertEqual(line.fields["a"].fields["x"], 42)
        self.assertEqual(line.fields["a"].fields["y"], 2)
        self.assertEqual(line.fields["b"].fields["x"], 3)
        self.assertEqual(p.call("mutate-let", []), 102)
        self.assertEqual(p.call("copy-on-read", []), 1)
        self.assertEqual(p.call("copy-on-assign", []), 1)
        self.assertEqual(p.call("nested-copy", []), 1)
        self.assertEqual(p.call("vec-copy", []), 5)
        self.assertIsNone(p.call("set-returns-void",
                                 [StructValue(StructType("Point"), {"x": 1, "y": 2})]))
        self.assertEqual(p.call("call-mut", []), 3)
        self.assertEqual(p.call("call-mut-nested", []), 3)
        self.assertEqual(p.call("call-mut-field", []), 3)
        self.assertEqual(p.call("rebind", []), 8)

        # Runtime guard when a non-struct is passed dynamically.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("mutate", [123])
        self.assertIn("set-field! requires a struct", str(cm.exception))

        bad_sources = [
            "(type P (struct [x i64])) (fn f [p P] -> void (set-field! p x))",
            "(type P (struct [x i64])) (fn f [p P] -> void (set-field! p x 1 2))",
            '(type P (struct [x i64])) (fn f [p P] -> void (set-field! p "x" 1))',
            "(type P (struct [x i64])) (fn f [p P] -> void (set-field! p 1 1))",
            "(type P (struct [x i64])) (fn f [p P] -> void (set-field! p z 1))",
            "(type P (struct [x i64])) (fn f [p P] -> void (set-field! p x true))",
            "(fn f [x i64] -> void (set-field! x x 1))",
            "(type P (struct [x i64])) (fn f [p P] -> i64 (set-field! p x 1))",
            "(type P (struct [x i64])) (fn f [p P] -> void (set-field! p x))",
            # Immutable bindings and non-lvalue targets are rejected.
            "(type P (struct [x i64])) (fn f [] -> void (let [p (P 1)] (set-field! p x 2)))",
            "(type P (struct [x i64])) (fn f [p P] -> void (set-field! p x 2))",
            "(type P (struct [x i64])) (fn f [] -> void (set-field! (P 1) x 2))",
            # Passing immutable/non-lvalue arguments to mutable parameters fails.
            "(type P (struct [x i64])) (fn g [(mut p P)] -> void (set-field! p x 2)) (fn f [] -> void (do (let [p (P 1)] (g p))))",
            "(type P (struct [x i64])) (fn g [(mut p P)] -> void (set-field! p x 2)) (fn f [] -> void (g (P 1)))",
            # Malformed mutable parameter syntax and disallowed positions.
            "(type P (struct [x i64])) (fn f [(mut p P q P)] -> void (do))",
            "(type P (struct [x i64])) (fn f [(mut p) P] -> void (do))",
            "(type P (struct [x i64])) (fn f [p (mut P)] -> void (do))",
            "(type P (struct [x i64])) (interface I (op f [(mut p P) P] -> void))",
            "(type P (struct [x i64])) (extern \"m\" f [(mut p P) P] -> void)",
        ]
        for src_bad in bad_sources:
            with self.subTest(src=src_bad):
                assert_type_error(self, src_bad)


if __name__ == "__main__":
    unittest.main()
