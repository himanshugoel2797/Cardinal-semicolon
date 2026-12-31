import os
import struct
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
from interpreter import Program, RuntimeError_  # noqa: E402
from ipcgen import IPCGenError, generate_stubs  # noqa: E402


BASE_SOURCE = """
(module demo.ipc)
(reflect)

(type Point (struct [x i32] [y i32]))
(type Handle (struct [c cap] [n u32]))
(type Status (enum [Ok] [Failed u32]))

(interface Rpc
  (op add [a u32 b u32] -> u32)
  (op scale [x f32] -> f32)
  (op negate [b bool] -> bool)
  (op point [p Point] -> Point)
  (op status [s Status] -> Status)
  (op locked [c cap x i32] -> i32)
  (op use-handle [h Handle] -> Handle)
  (oneway notify [event u32]))

(fn Rpc-add-impl [a u32 b u32] -> u32 (+ a b))
(fn Rpc-scale-impl [x f32] -> f32 (* x 2.0))
(fn Rpc-negate-impl [b bool] -> bool (! b))
(fn Rpc-point-impl [p Point] -> Point (Point (+ (field p x) 1) (field p y)))
(fn Rpc-status-impl [s Status] -> Status s)
(fn Rpc-locked-impl [c cap x i32] -> i32 (+ x (as (as c u64) i32)))
(fn Rpc-use-handle-impl [h Handle] -> Handle h)
(fn Rpc-notify-impl [event u32] -> void (do))

(fn mk-point [x i32 y i32] -> Point (Point x y))
(fn mk-handle [c cap n u32] -> Handle (Handle c n))
(fn mk-failed [x u32] -> Status (Status.Failed x))
(fn get-failed [s Status] -> u32 (match s ((Failed x) x) (_ 0)))
(fn main [] -> i64 0)
"""


class MockTransport:
    def __init__(self):
        self.calls = []
        self.oneway_calls = []
        self.valid_caps = {5, 7, 9}
        self.reply_override = None

    def cap_valid(self, c):
        return int(c) in self.valid_caps

    def ipc_call(self, endpoint, op, req):
        req = bytes(req)
        self.calls.append((int(endpoint), int(op), req))
        if self.reply_override is not None:
            return bytearray(self.reply_override)
        if op == 0:  # add u32 u32 -> u32
            a, b = struct.unpack("<II", req)
            return bytearray(struct.pack("<I", (a + b) & 0xFFFFFFFF))
        if op == 1:  # scale f32 -> f32
            x, = struct.unpack("<f", req)
            return bytearray(struct.pack("<f", x * 2.0))
        if op == 2:  # negate bool -> bool
            return bytearray([0 if req[0] else 1])
        if op == 3:  # point
            x, y = struct.unpack("<ii", req)
            return bytearray(struct.pack("<ii", x + 1, y))
        if op == 4:  # status
            tag, payload = struct.unpack("<II", req)
            return bytearray(struct.pack("<II", tag, payload))
        if op == 5:  # locked cap i32 -> i32
            c, x = struct.unpack("<Qi", req)
            return bytearray(struct.pack("<i", x + (c & 0x7FFFFFFF)))
        if op == 6:  # use-handle Handle -> Handle
            c, n = struct.unpack("<QI", req)
            return bytearray(struct.pack("<QI", c, n))
        raise AssertionError(f"unexpected op {op}")

    def ipc_call_oneway(self, endpoint, op, req):
        self.oneway_calls.append((int(endpoint), int(op), bytes(req)))
        return None


class IPCTestBase(unittest.TestCase):
    def make_program(self, extra=""):
        stubs = generate_stubs(Program(BASE_SOURCE + extra).checked)
        self.transport = MockTransport()
        return Program(
            BASE_SOURCE + extra + "\n" + stubs,
            host_functions={
                "ipc-cap-valid": self.transport.cap_valid,
                "ipc-call": self.transport.ipc_call,
                "ipc-call-oneway": self.transport.ipc_call_oneway,
            },
        )


class IPCTests(IPCTestBase):
    def test_client_stubs_encode_call_and_decode(self):
        p = self.make_program()
        self.assertEqual(p.call("Rpc-add", [5, 2, 3]), 5)
        self.assertEqual(self.transport.calls[-1], (5, 0, struct.pack("<II", 2, 3)))

        self.assertAlmostEqual(p.call("Rpc-scale", [5, 1.5]), 3.0)
        self.assertEqual(self.transport.calls[-1][:2], (5, 1))

        self.assertFalse(p.call("Rpc-negate", [5, True]))
        self.assertEqual(self.transport.calls[-1][2], b"\x01")
        self.assertTrue(p.call("Rpc-negate", [5, False]))
        self.assertEqual(self.transport.calls[-1][2], b"\x00")

        pt = p.call("Rpc-point", [5, p.call("mk-point", [10, 20])])
        self.assertEqual(p.call("mk-point", [10, 20]).fields["x"], 10)
        self.assertEqual(pt.fields["x"], 11)
        self.assertEqual(pt.fields["y"], 20)

        st = p.call("Rpc-status", [5, p.call("mk-failed", [77])])
        self.assertEqual(p.call("get-failed", [st]), 77)

        self.assertEqual(p.call("Rpc-locked", [5, 7, 11]), 18)

    def test_capability_validation_recursive(self):
        p = self.make_program()
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Rpc-add", [0, 1, 2])
        self.assertIn("invalid capability", str(cm.exception))
        self.assertEqual(self.transport.calls, [])

        with self.assertRaises(RuntimeError_) as cm:
            p.call("Rpc-locked", [5, 0, 11])
        self.assertIn("invalid capability", str(cm.exception))
        self.assertEqual(self.transport.calls, [])

        # Capability nested in a struct field must also be validated.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Rpc-use-handle", [5, p.call("mk-handle", [0, 3])])
        self.assertIn("invalid capability", str(cm.exception))
        self.assertEqual(self.transport.calls, [])

        h = p.call("Rpc-use-handle", [5, p.call("mk-handle", [9, 3])])
        self.assertEqual(h.fields["c"], 9)
        self.assertEqual(h.fields["n"], 3)
        self.assertEqual(self.transport.calls[-1], (5, 6, struct.pack("<QI", 9, 3)))

    def test_oneway_stub(self):
        p = self.make_program()
        self.assertIsNone(p.call("Rpc-notify", [5, 9]))
        self.assertEqual(self.transport.calls, [])
        self.assertEqual(self.transport.oneway_calls, [(5, 7, struct.pack("<I", 9))])

    def test_wire_size_validation(self):
        p = self.make_program()
        self.transport.reply_override = b"\x00" * 3  # add reply must be 4 bytes
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Rpc-add", [5, 1, 2])
        self.assertIn("wire size mismatch", str(cm.exception))

        with self.assertRaises(RuntimeError_) as cm:
            p.call("Rpc-add-server", [bytearray(b"\x01\x02\x03")])
        self.assertIn("wire size mismatch", str(cm.exception))

        with self.assertRaises(RuntimeError_) as cm:
            p.call("Rpc-point-server", [bytearray(struct.pack("<ii", 1, 2)) + b"\x00"])
        self.assertIn("wire size mismatch", str(cm.exception))

    def test_server_stubs_and_dispatch(self):
        p = self.make_program()
        req = bytearray(struct.pack("<II", 4, 5))
        self.assertEqual(bytes(p.call("Rpc-add-server", [req])), struct.pack("<I", 9))
        self.assertEqual(bytes(p.call("Rpc-dispatch", [0, req])), struct.pack("<I", 9))

        point_req = bytearray(struct.pack("<ii", 10, 20))
        point_rep = bytes(p.call("Rpc-point-server", [point_req]))
        self.assertEqual(point_rep, struct.pack("<ii", 11, 20))

        status_req = bytearray(struct.pack("<II", 1, 77))
        status_rep = bytes(p.call("Rpc-status-server", [status_req]))
        self.assertEqual(status_rep, struct.pack("<II", 1, 77))

        # Unknown enum tag in request must trap.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Rpc-status-server", [bytearray(struct.pack("<II", 9, 0))])
        self.assertIn("invalid enum tag", str(cm.exception))

        # Unknown opcode in dispatch must trap.
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Rpc-dispatch", [99, req])
        self.assertIn("unknown interface op", str(cm.exception))

        # Oneway server returns an empty reply and calls impl.
        self.assertEqual(bytes(p.call("Rpc-notify-server", [bytearray(struct.pack("<I", 7))])), b"")

        # Nested capability in server request is validated too.
        bad_handle = bytearray(struct.pack("<QI", 0, 1))
        with self.assertRaises(RuntimeError_) as cm:
            p.call("Rpc-use-handle-server", [bad_handle])
        self.assertIn("invalid capability", str(cm.exception))

    def test_generator_rejects_dynamic_and_empty_interfaces(self):
        with self.assertRaises(IPCGenError):
            generate_stubs(Program(
                "(interface Dyn (op f [data bytes] -> bytes))").checked)
        with self.assertRaises(IPCGenError):
            generate_stubs(Program("(interface Empty)").checked)
        with self.assertRaises(IPCGenError):
            generate_stubs(Program(
                "(interface A (op f [] -> void))").checked, ["Missing"])
        # Interface selection works.
        src = """
        (interface A (op f [x u32] -> u32))
        (interface B (op g [x u32] -> u32))
        """
        stubs = generate_stubs(Program(src).checked, ["B"])
        self.assertIn("B-g", stubs)
        self.assertNotIn("(fn A-f", stubs)


if __name__ == "__main__":
    unittest.main()
