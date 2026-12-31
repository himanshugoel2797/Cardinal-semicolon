#!/usr/bin/env python3
"""Host-side tests for tools/dispatchgen/dispatchgen.py.

Run directly:
    python3 tools/dispatchgen/tests/test_dispatchgen.py

Or with unittest:
    python3 -m unittest discover -s tools/dispatchgen/tests
"""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

# Make the generator importable regardless of the current working directory.
_TOOL_DIR = Path(__file__).resolve().parents[1]
if str(_TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(_TOOL_DIR))

import dispatchgen  # noqa: E402


BASIC_IDL = """\
# Example interface
interface blk version 2 {
    # Read a block and report status.
    op read(in u64 lba, in bytes buf[512], out bytes data[512], out i32 status);
    op ping();
}
"""


class ParseTests(unittest.TestCase):
    def test_parse_basic(self):
        iface = dispatchgen.parse_idl(BASIC_IDL)
        self.assertEqual(iface.name, "blk")
        self.assertEqual(iface.version, 2)
        self.assertEqual([op.name for op in iface.operations], ["read", "ping"])
        self.assertEqual([op.opcode for op in iface.operations], [1, 2])

        read, ping = iface.operations
        self.assertEqual(
            [(f.direction, f.c_type, f.name, f.is_bytes, f.array_len) for f in read.fields],
            [
                ("in", "uint64_t", "lba", False, None),
                ("in", "uint8_t", "buf", True, 512),
                ("out", "uint8_t", "data", True, 512),
                ("out", "int32_t", "status", False, None),
            ],
        )
        self.assertEqual(read.in_fields, read.fields[:2])
        self.assertEqual(read.out_fields, read.fields[2:])
        self.assertEqual(ping.fields, ())
        self.assertEqual(ping.in_fields, ())
        self.assertEqual(ping.out_fields, ())

    def test_all_scalar_types(self):
        idl = """\
        interface types version 1 {
            op all(
                in u8 a, in u16 b, in u32 c, in u64 d,
                in i8 e, in i16 f, in i32 g, in i64 h,
                in bool i,
                out u8 j, out u16 k, out u32 l, out u64 m,
                out i8 n, out i16 o, out i32 p, out i64 q,
                out bool r
            );
        }
        """
        iface = dispatchgen.parse_idl(idl)
        fields = iface.operations[0].fields
        self.assertEqual(
            [f.c_type for f in fields],
            [
                "uint8_t", "uint16_t", "uint32_t", "uint64_t",
                "int8_t", "int16_t", "int32_t", "int64_t",
                "bool",
                "uint8_t", "uint16_t", "uint32_t", "uint64_t",
                "int8_t", "int16_t", "int32_t", "int64_t",
                "bool",
            ],
        )

    def test_whitespace_and_comments(self):
        idl = (
            "# leading comment\n"
            "\n"
            "interface   foo   version 1 {\n"
            "\t# inner comment\n"
            "op a( in u32 x , out u32 y ) ; # trailing comment\n"
            "}\n"
            "# trailing comment\n"
        )
        iface = dispatchgen.parse_idl(idl)
        self.assertEqual(iface.name, "foo")
        self.assertEqual(len(iface.operations), 1)
        self.assertEqual([f.name for f in iface.operations[0].fields], ["x", "y"])

    def test_single_line_interface(self):
        iface = dispatchgen.parse_idl(
            "interface x version 7 { op y(in bool flag); }"
        )
        self.assertEqual(iface.version, 7)
        self.assertEqual(iface.operations[0].fields[0].c_type, "bool")

    def test_opcode_assignment_is_declaration_order(self):
        idl = """\
        interface ord version 1 {
            op z();
            op a();
            op m();
        }
        """
        iface = dispatchgen.parse_idl(idl)
        self.assertEqual([(o.name, o.opcode) for o in iface.operations],
                         [("z", 1), ("a", 2), ("m", 3)])

    def test_large_array_length(self):
        idl = "interface x version 1 { op y(in bytes b[4096]); }"
        iface = dispatchgen.parse_idl(idl)
        self.assertEqual(iface.operations[0].fields[0].array_len, 4096)


    def test_cap_oneway_shared_parse(self):
        idl = """\
        interface io version 1 {
            op send(in cap ep, in u32 val, out cap echoed, out u32 out);
            op notify(in u32 v) oneway;
            op share(in shared bytes buf[64], out shared bytes data[128]);
        }
        """
        iface = dispatchgen.parse_idl(idl)
        send, notify, share = iface.operations
        self.assertFalse(send.oneway)
        self.assertTrue(notify.oneway)
        self.assertEqual(notify.out_fields, ())
        self.assertFalse(share.oneway)
        self.assertEqual(send.fields[0].c_type, "ipc_cap_t")
        self.assertEqual(send.fields[2].c_type, "ipc_cap_t")
        buf = share.fields[0]
        self.assertTrue(buf.is_shared)
        self.assertFalse(buf.is_bytes)
        self.assertEqual(buf.c_type, "ipc_shared_buf_t")
        self.assertEqual(buf.array_len, 64)
        data = share.fields[1]
        self.assertTrue(data.is_shared)
        self.assertEqual(data.direction, "out")
        self.assertEqual(data.array_len, 128)
        self.assertEqual(dispatchgen._struct_size(share.fields),
                         16 + 16)


class InvalidInputTests(unittest.TestCase):
    def assertRejected(self, text, fragment=None):
        with self.assertRaises(dispatchgen.IDLError) as cm:
            dispatchgen.parse_idl(text)
        if fragment is not None:
            self.assertIn(fragment, str(cm.exception))

    def test_empty_input(self):
        self.assertRejected("", "empty input")
        self.assertRejected("# only a comment\n\n", "empty input")

    def test_missing_interface_header(self):
        self.assertRejected("op x();", "interface")
        self.assertRejected("interface foo version 1", "{")

    def test_missing_version(self):
        self.assertRejected("interface foo { op x(); }", "version")
        self.assertRejected("interface foo version { op x(); }", "version")

    def test_bad_version(self):
        self.assertRejected("interface foo version 0 { op x(); }", ">= 1")
        self.assertRejected("interface foo version -1 { op x(); }", "unexpected character")
        self.assertRejected("interface foo version abc { op x(); }", "version")

    def test_no_operations(self):
        self.assertRejected("interface foo version 1 { }", "at least one operation")

    def test_unterminated_interface(self):
        self.assertRejected("interface foo version 1 { op x();", "unterminated")

    def test_trailing_tokens(self):
        self.assertRejected(
            "interface foo version 1 { op x(); } interface bar version 1 { op y(); }",
            "trailing",
        )

    def test_duplicate_op_names(self):
        self.assertRejected(
            "interface foo version 1 { op x(); op x(); }", "duplicate operation"
        )

    def test_duplicate_op_names_case_insensitive(self):
        # Generated symbols are lowercased, so Foo and foo would collide.
        self.assertRejected(
            "interface foo version 1 { op Foo(); op foo(); }", "duplicate operation"
        )

    def test_duplicate_field_names(self):
        self.assertRejected(
            "interface foo version 1 { op x(in u32 a, in u32 a); }",
            "duplicate field",
        )
        # Field names are unique per op even across directions.
        self.assertRejected(
            "interface foo version 1 { op x(in u32 a, out u32 a); }",
            "duplicate field",
        )
        # Same field name in different ops is fine.
        iface = dispatchgen.parse_idl(
            "interface foo version 1 { op x(in u32 a); op y(in u32 a); }"
        )
        self.assertEqual(len(iface.operations), 2)

    def test_generated_symbol_collisions(self):
        # op dispatch collides with the generated <prefix>_dispatch table.
        self.assertRejected(
            "interface foo version 1 { op dispatch(); }", "collision"
        )
        # op ping + op handle_ping both generate foo_handle_ping.
        self.assertRejected(
            "interface foo version 1 { op ping(); op handle_ping(); }", "collision"
        )
        # op ping + op ping_req_t both generate foo_ping_req_t.
        self.assertRejected(
            "interface foo version 1 { op ping(); op ping_req_t(); }", "collision"
        )
        # op ping + op wrap_ping both generate foo_wrap_ping.
        self.assertRejected(
            "interface foo version 1 { op ping(); op wrap_ping(); }", "collision"
        )
        # Reverse declaration order must be rejected as well.
        self.assertRejected(
            "interface foo version 1 { op handle_ping(); op ping(); }", "collision"
        )
        self.assertRejected(
            "interface foo version 1 { op ping_req_t(); op ping(); }", "collision"
        )
        # interface ipc + op call generates ipc_call, colliding with the runtime.
        self.assertRejected(
            "interface ipc version 1 { op call(); }", "collision"
        )
        self.assertRejected(
            "interface ipc version 1 { op cap_t(); }", "collision"
        )
        self.assertRejected(
            "interface ipc version 1 { op endpoint_create(); }", "collision"
        )

    def test_field_names_colliding_with_includes(self):
        for name in (
            "bool",
            "true",
            "false",
            "NULL",
            "uint8_t",
            "uint32_t",
            "int64_t",
            "cs_error",
            "CS_OK",
            "ipc_cap_t",
            "ipc_handler_fn",
            "ipc_dispatch_entry_t",
            "ipc_call",
            "IPC_CAP_INVALID",
            "IPC_MAX_OPS",
        ):
            with self.subTest(name=name):
                self.assertRejected(
                    f"interface foo version 1 {{ op x(in u32 {name}); }}",
                    "reserved",
                )
        self.assertRejected(
            "interface foo version 1 { op x(in bytes NULL[4]); }", "reserved"
        )

    def test_field_name_colliding_with_generated_identifier(self):
        self.assertRejected(
            "interface blk version 1 { op read(in u32 BLK_OP_READ); }",
            "collides",
        )
        self.assertRejected(
            "interface blk version 1 { op read(in u32 blk_dispatch); }",
            "collides",
        )

    def test_operation_limit(self):
        ops256 = "\n".join(f"op op{i}();" for i in range(256))
        iface = dispatchgen.parse_idl(
            f"interface big version 1 {{ {ops256} }}"
        )
        self.assertEqual(len(iface.operations), 256)

        ops257 = "\n".join(f"op op{i}();" for i in range(257))
        self.assertRejected(
            f"interface big version 1 {{ {ops257} }}",
            "more than 256 operations",
        )

    def test_wire_size_overflow(self):
        # Byte array length does not fit in uint32_t.
        self.assertRejected(
            "interface foo version 1 { op x(in bytes b[4294967296]); }",
            "uint32_t",
        )
        # Two byte arrays whose combined request size exceeds uint32_t.
        self.assertRejected(
            "interface foo version 1 { op x(in bytes a[4294967295], in bytes b[1]); }",
            "uint32_t",
        )
        # Padding/alignment pushes the request struct over uint32_t.
        self.assertRejected(
            "interface foo version 1 { op x(in bytes a[4294967295], in u64 b); }",
            "uint32_t",
        )
        # Reply-side overflow is checked independently.
        self.assertRejected(
            "interface foo version 1 { op x(out bytes a[4294967295], out bytes b[1]); }",
            "uint32_t",
        )
        # The maximum uint32_t struct size is still accepted.
        iface = dispatchgen.parse_idl(
            "interface foo version 1 { op x(in bytes a[4294967295]); }"
        )
        self.assertEqual(iface.operations[0].fields[0].array_len, 4294967295)

    def test_bad_array_length(self):
        self.assertRejected(
            "interface foo version 1 { op x(in bytes b[0]); }", ">= 1"
        )
        self.assertRejected(
            "interface foo version 1 { op x(in bytes b[]); }", "length"
        )
        self.assertRejected(
            "interface foo version 1 { op x(in bytes b[-1]); }", "unexpected character"
        )

    def test_bytes_requires_array(self):
        self.assertRejected(
            "interface foo version 1 { op x(in bytes b); }", "["
        )
        self.assertRejected(
            "interface foo version 1 { op x(in bytes b[4); }", "]"
        )

    def test_scalar_does_not_allow_array(self):
        self.assertRejected(
            "interface foo version 1 { op x(in u32 a[4]); }", ")"
        )

    def test_unknown_type(self):
        self.assertRejected(
            "interface foo version 1 { op x(in u128 a); }", "unknown field type"
        )
        self.assertRejected(
            "interface foo version 1 { op x(in string a); }", "unknown field type"
        )

    def test_unknown_direction(self):
        self.assertRejected(
            "interface foo version 1 { op x(input u32 a); }", "expected 'in' or 'out'"
        )
        self.assertRejected(
            "interface foo version 1 { op x(u32 a); }", "expected 'in' or 'out'"
        )

    def test_missing_field_parts(self):
        self.assertRejected(
            "interface foo version 1 { op x(in u32); }", "field name"
        )
        self.assertRejected(
            "interface foo version 1 { op x(in); }", "field type"
        )

    def test_bad_field_list_punctuation(self):
        self.assertRejected(
            "interface foo version 1 { op x(in u32 a,); }", "expected 'in' or 'out'"
        )
        self.assertRejected(
            "interface foo version 1 { op x(in u32 a out u32 b); }", ")"
        )
        self.assertRejected(
            "interface foo version 1 { op x(in u32 a) }", ";"
        )
        self.assertRejected(
            "interface foo version 1 { op x in u32 a); }", "("
        )

    def test_invalid_identifiers_and_keywords(self):
        self.assertRejected(
            "interface foo version 1 { op 1bad(); }", "operation name"
        )
        self.assertRejected(
            "interface foo version 1 { op x(in u32 9n); }", "field name"
        )
        self.assertRejected(
            "interface foo version 1 { op x(in u32 int); }", "C keyword"
        )
        self.assertRejected(
            "interface int version 1 { op x(); }", "C keyword"
        )
        self.assertRejected(
            "interface foo version 1 { op x(in u32 @bad); }", "unexpected character"
        )

    def test_missing_op_keyword(self):
        self.assertRejected(
            "interface foo version 1 { read(); }", "op"
        )

    def test_empty_parens_with_comma(self):
        self.assertRejected(
            "interface foo version 1 { op x(,); }", "expected 'in' or 'out'"
        )


    def test_oneway_with_out_field_rejected(self):
        self.assertRejected(
            "interface foo version 1 { op x(out u32 a) oneway; }",
            "oneway",
        )

    def test_shared_requires_bytes(self):
        self.assertRejected(
            "interface foo version 1 { op x(in shared u32 a); }",
            "shared",
        )
        self.assertRejected(
            "interface foo version 1 { op x(in shared cap c); }",
            "shared",
        )

    def test_shared_bounds(self):
        self.assertRejected(
            "interface foo version 1 { op x(in shared bytes b[0]); }",
            ">= 1",
        )
        self.assertRejected(
            "interface foo version 1 { op x(in shared bytes b); }",
            "[",
        )

    def test_cap_and_shared_reserved_names(self):
        for name in (
            "ipc_shared_buf_t", "ipc_call_oneway", "ipc_cap_is_valid",
            "ipc_region_create", "ipc_region_map", "ipc_region_cap_validate",
            "IPC_CAP_QUALIFIER", "IPC_MUST_CHECK",
            "MUST_CHECK", "INTERRUPT", "CARDINAL_EXPORT", "CARDINAL_ENTRY",
            "PERCORE", "__user", "__kernel", "__shared", "__dma", "__mmio",
            "__TINYC__", "__ATOMIC_RELAXED", "__ATOMIC_SEQ_CST",
        ):
            with self.subTest(name=name):
                self.assertRejected(
                    f"interface foo version 1 {{ op x(in u32 {name}); }}",
                    "reserved",
                )


class GeneratedCodeTests(unittest.TestCase):
    def setUp(self):
        self.iface = dispatchgen.parse_idl(BASIC_IDL)
        self.header = dispatchgen.generate_header(self.iface)
        self.source = dispatchgen.generate_source(self.iface, "blk.h")

    def test_header_guard_and_includes(self):
        self.assertIn("#ifndef CARDINAL_BLK_DISPATCH_H", self.header)
        self.assertIn("#define CARDINAL_BLK_DISPATCH_H", self.header)
        self.assertIn("#endif /* CARDINAL_BLK_DISPATCH_H */", self.header)
        for include in (
            "#include <stdint.h>",
            "#include <stdbool.h>",
            "#include <stddef.h>",
            "#include <cardinal/cs_error.h>",
            '#include "SysIPC/ipc.h"',
        ):
            self.assertIn(include, self.header)

    def test_header_opcodes_and_count(self):
        self.assertIn("#define BLK_VERSION 2", self.header)
        self.assertIn("#define BLK_OP_READ 1", self.header)
        self.assertIn("#define BLK_OP_PING 2", self.header)
        self.assertIn("#define BLK_DISPATCH_COUNT 2", self.header)
        self.assertLess(
            self.header.index("#define BLK_OP_READ 1"),
            self.header.index("#define BLK_OP_PING 2"),
        )

    def test_header_structs_preserve_field_order(self):
        expected_req = (
            "typedef struct blk_read_req_t {\n"
            "    uint64_t lba;\n"
            "    uint8_t buf[512];\n"
            "} blk_read_req_t;"
        )
        expected_rep = (
            "typedef struct blk_read_rep_t {\n"
            "    uint8_t data[512];\n"
            "    int32_t status;\n"
            "} blk_read_rep_t;"
        )
        self.assertIn(expected_req, self.header)
        self.assertIn(expected_rep, self.header)
        # In fields only in req, out fields only in rep.
        req_block = self.header.split("blk_read_req_t;")[0]
        self.assertNotIn("status", req_block)
        self.assertNotIn("data", req_block)
        rep_block = self.header.split("blk_read_rep_t;")[0].split("blk_read_rep_t {")[-1]
        self.assertNotIn("lba", rep_block)
        self.assertNotIn("buf", rep_block)

    def test_empty_structs_use_reserved_dummy(self):
        expected_req = (
            "typedef struct blk_ping_req_t {\n"
            "    uint8_t reserved;\n"
            "} blk_ping_req_t;"
        )
        expected_rep = (
            "typedef struct blk_ping_rep_t {\n"
            "    uint8_t reserved;\n"
            "} blk_ping_rep_t;"
        )
        self.assertIn(expected_req, self.header)
        self.assertIn(expected_rep, self.header)
        # Only the two empty ping structs get the dummy field.
        self.assertEqual(self.header.count("uint8_t reserved;"), 2)

    def test_header_handler_decls_and_typedefs(self):
        self.assertIn(
            "cs_error blk_handle_read(void *ctx, const blk_read_req_t *req, blk_read_rep_t *rep);",
            self.header,
        )
        self.assertIn(
            "typedef cs_error (*blk_read_handler_t)(void *ctx, const blk_read_req_t *req, blk_read_rep_t *rep);",
            self.header,
        )
        self.assertIn(
            "cs_error blk_handle_ping(void *ctx, const blk_ping_req_t *req, blk_ping_rep_t *rep);",
            self.header,
        )
        self.assertIn(
            "typedef cs_error (*blk_ping_handler_t)(void *ctx, const blk_ping_req_t *req, blk_ping_rep_t *rep);",
            self.header,
        )

    def test_header_client_prototypes_and_dispatch_decl(self):
        self.assertIn(
            "cs_error blk_read(ipc_cap_t cap, const blk_read_req_t *req, blk_read_rep_t *rep);",
            self.header,
        )
        self.assertIn(
            "cs_error blk_ping(ipc_cap_t cap, const blk_ping_req_t *req, blk_ping_rep_t *rep);",
            self.header,
        )
        self.assertIn(
            "extern const ipc_dispatch_entry_t blk_dispatch[];", self.header
        )

    def test_source_includes_header(self):
        self.assertIn('#include "blk.h"', self.source)
        self.assertNotIn("/tmp/", self.source)
        self.assertNotIn("CARDINAL_BLK_DISPATCH_H", self.source)

    def test_source_client_stubs(self):
        self.assertIn(
            "cs_error blk_read(ipc_cap_t cap, const blk_read_req_t *req, blk_read_rep_t *rep) {",
            self.source,
        )
        self.assertIn(
            "return ipc_call(cap, BLK_OP_READ, req, (uint32_t)sizeof(*req), rep, (uint32_t)sizeof(*rep));",
            self.source,
        )
        self.assertIn(
            "return ipc_call(cap, BLK_OP_PING, req, (uint32_t)sizeof(*req), rep, (uint32_t)sizeof(*rep));",
            self.source,
        )
        # Each stub must reject NULL request/reply pointers.
        self.assertEqual(self.source.count("if (req == NULL || rep == NULL) {"), 4)
        # 2 client stubs + 2 wrappers with NULL and size checks each.
        self.assertEqual(self.source.count("return CS_INVALIDARG;"), 6)

    def test_source_wrappers(self):
        self.assertIn(
            "static cs_error blk_wrap_read(void *ctx, const void *req, uint32_t req_len, void *rep, uint32_t rep_len) {",
            self.source,
        )
        self.assertIn(
            "if (req_len != (uint32_t)sizeof(blk_read_req_t) || rep_len != (uint32_t)sizeof(blk_read_rep_t)) {",
            self.source,
        )
        self.assertIn(
            "return blk_handle_read(ctx, (const blk_read_req_t *)req, (blk_read_rep_t *)rep);",
            self.source,
        )
        self.assertIn(
            "static cs_error blk_wrap_ping(void *ctx, const void *req, uint32_t req_len, void *rep, uint32_t rep_len) {",
            self.source,
        )
        self.assertIn(
            "return blk_handle_ping(ctx, (const blk_ping_req_t *)req, (blk_ping_rep_t *)rep);",
            self.source,
        )

    def test_source_dispatch_table(self):
        self.assertIn("const ipc_dispatch_entry_t blk_dispatch[] = {", self.source)
        self.assertIn(".op = BLK_OP_READ,", self.source)
        self.assertIn(".req_size = (uint32_t)sizeof(blk_read_req_t),", self.source)
        self.assertIn(".rep_size = (uint32_t)sizeof(blk_read_rep_t),", self.source)
        self.assertIn(".handler = blk_wrap_read,", self.source)
        self.assertIn(".op = BLK_OP_PING,", self.source)
        self.assertIn(".req_size = (uint32_t)sizeof(blk_ping_req_t),", self.source)
        self.assertIn(".rep_size = (uint32_t)sizeof(blk_ping_rep_t),", self.source)
        self.assertIn(".handler = blk_wrap_ping,", self.source)
        # Table entries are emitted in opcode order.
        self.assertLess(
            self.source.index(".op = BLK_OP_READ,"),
            self.source.index(".op = BLK_OP_PING,"),
        )
        self.assertTrue(self.source.rstrip().endswith("};"))

    def test_case_normalization(self):
        idl = "interface MyIFace version 1 { op DoThing(in u32 X); }"
        iface = dispatchgen.parse_idl(idl)
        header = dispatchgen.generate_header(iface)
        source = dispatchgen.generate_source(iface, "myiface.h")
        self.assertIn("#ifndef CARDINAL_MYIFACE_DISPATCH_H", header)
        self.assertIn("#define MYIFACE_OP_DOTHING 1", header)
        self.assertIn("#define MYIFACE_DISPATCH_COUNT 1", header)
        self.assertIn("typedef struct myiface_dothing_req_t {", header)
        self.assertIn("    uint32_t X;", header)
        self.assertIn("myiface_dothing(ipc_cap_t cap", header)
        self.assertIn("myiface_handle_dothing", source)
        self.assertIn("myiface_wrap_dothing", source)
        self.assertIn("MYIFACE_OP_DOTHING", source)

    def test_oneway_does_not_reserve_unused_reply_type(self):
        # Oneway operations do not emit <prefix>_<op>_rep_t, so an op named
        # <op>_rep_t should not falsely collide with it.
        iface = dispatchgen.parse_idl(
            "interface foo version 1 { op ping() oneway; op ping_rep_t(); }"
        )
        self.assertEqual([o.name for o in iface.operations], ["ping", "ping_rep_t"])

    def test_deterministic_output(self):
        h1 = dispatchgen.generate_header(self.iface)
        h2 = dispatchgen.generate_header(self.iface)
        s1 = dispatchgen.generate_source(self.iface, "blk.h")
        s2 = dispatchgen.generate_source(self.iface, "blk.h")
        self.assertEqual(h1, h2)
        self.assertEqual(s1, s2)
        self.assertTrue(h1.endswith("\n"))
        self.assertTrue(s1.endswith("\n"))


    def test_oneway_and_shared_codegen(self):
        idl = """\
        interface io version 1 {
            op notify(in u32 v) oneway;
            op share(in shared bytes buf[64], out shared bytes data[128]);
        }
        """
        iface = dispatchgen.parse_idl(idl)
        header = dispatchgen.generate_header(iface)
        source = dispatchgen.generate_source(iface, "io.h")
        # Oneway: request-only handler/client signatures, no reply struct.
        self.assertNotIn("io_notify_rep_t", header)
        self.assertIn("cs_error io_handle_notify(void *ctx, const io_notify_req_t *req);", header)
        self.assertIn("typedef cs_error (*io_notify_handler_t)(void *ctx, const io_notify_req_t *req);", header)
        self.assertIn("cs_error io_notify(ipc_cap_t cap, const io_notify_req_t *req);", header)
        self.assertIn("return ipc_call_oneway(cap, IO_OP_NOTIFY, req, (uint32_t)sizeof(*req));", source)
        self.assertIn(".rep_size = 0,", source)
        self.assertIn(".oneway = 1,", source)
        # Shared buffers are bounded structs and validated by the wrapper.
        self.assertIn("    ipc_shared_buf_t buf;", header)
        self.assertIn("    ipc_shared_buf_t data;", header)
        self.assertIn("req->buf.len > req->buf.max_len", source)
        self.assertIn("req->buf.len > 64u", source)
        self.assertIn("rep->data.len > rep->data.max_len", source)
        self.assertIn("rep->data.len > 128u", source)
        self.assertIn("ipc_region_cap_validate(req->buf.cap, req->buf.max_len)", source)
        self.assertIn("cs_error _err = ipc_call(", source)
        self.assertIn("cs_error _err = io_handle_share(", source)
        self.assertIn('_Static_assert(sizeof(io_share_req_t) ==', header)
        self.assertIn('_Static_assert(_Alignof(io_share_req_t) ==', header)

class CliTests(unittest.TestCase):
    def test_cli_writes_files_and_is_deterministic(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            iface = root / "blk.iface"
            iface.write_text(BASIC_IDL, encoding="utf-8")
            header = root / "blk.h"
            source = root / "blk.c"

            rc = dispatchgen.main(
                [str(iface), "--header", str(header), "--source", str(source)]
            )
            self.assertEqual(rc, 0)
            self.assertTrue(header.is_file())
            self.assertTrue(source.is_file())
            first_header = header.read_text(encoding="utf-8")
            first_source = source.read_text(encoding="utf-8")

            rc = dispatchgen.main(
                [str(iface), "--header", str(header), "--source", str(source)]
            )
            self.assertEqual(rc, 0)
            self.assertEqual(header.read_text(encoding="utf-8"), first_header)
            self.assertEqual(source.read_text(encoding="utf-8"), first_source)

    def test_cli_via_subprocess(self):
        script = _TOOL_DIR / "dispatchgen.py"
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            iface = root / "x.iface"
            iface.write_text("interface x version 1 { op y(in u8 a, out u8 b); }\n")
            header = root / "x.h"
            source = root / "x.c"
            proc = subprocess.run(
                [sys.executable, str(script), str(iface),
                 "--header", str(header), "--source", str(source)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("X_OP_Y 1", header.read_text())
            self.assertIn('#include "x.h"', source.read_text())

    def test_cli_invalid_input_fails_without_writing(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            iface = root / "bad.iface"
            iface.write_text("interface x version 1 { }\n", encoding="utf-8")
            header = root / "bad.h"
            source = root / "bad.c"
            proc = subprocess.run(
                [sys.executable, str(_TOOL_DIR / "dispatchgen.py"), str(iface),
                 "--header", str(header), "--source", str(source)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("bad.iface", proc.stderr)
            self.assertFalse(header.exists())
            self.assertFalse(source.exists())

    def test_cli_missing_input_file(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            proc = subprocess.run(
                [sys.executable, str(_TOOL_DIR / "dispatchgen.py"),
                 str(root / "missing.iface"),
                 "--header", str(root / "out.h"),
                 "--source", str(root / "out.c")],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("cannot read", proc.stderr)

    def test_cli_requires_output_arguments(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            iface = root / "x.iface"
            iface.write_text("interface x version 1 { op y(); }\n")
            proc = subprocess.run(
                [sys.executable, str(_TOOL_DIR / "dispatchgen.py"), str(iface)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("--header", proc.stderr)


# ---------------------------------------------------------------------------
# Optional compile-and-run smoke test (skipped if gcc is unavailable).
# ---------------------------------------------------------------------------

STUB_CS_ERROR_H = """\
#ifndef CARDINAL_CS_ERROR_H
#define CARDINAL_CS_ERROR_H
typedef int cs_error;
#define CS_OK 0
#define CS_UNKN (-1)
#define CS_OUTOFMEM (-2)
#define CS_INVALIDARG (-3)
#define CS_DNE (-4)
#define CS_EXISTS (-5)
#define CS_FAILURE (-6)
#define CS_TYPEMISMATCH (-7)
#define CS_ALREADYMAPPED (-8)
#define CS_NOMAPPING (-9)
#define CS_CONTINUE (-10)
#endif
"""

STUB_IPC_H = """\
#ifndef SYSIPC_IPC_H
#define SYSIPC_IPC_H
#include <stdint.h>
#include <stdbool.h>
#include <cardinal/cs_error.h>
typedef uint64_t ipc_cap_t;
#define IPC_CAP_INVALID ((ipc_cap_t)0)
#ifndef IPC_MUST_CHECK
#define IPC_MUST_CHECK __attribute__((warn_unused_result))
#endif
typedef struct ipc_shared_buf {
    ipc_cap_t cap;
    uint32_t len;
    uint32_t max_len;
} ipc_shared_buf_t;
typedef cs_error (*ipc_handler_fn)(void *ctx, const void *req,
                                   uint32_t req_len, void *rep,
                                   uint32_t rep_len);
typedef struct {
    uint32_t op;
    uint32_t req_size;
    uint32_t rep_size;
    ipc_handler_fn handler;
    uint32_t oneway;
} ipc_dispatch_entry_t;
cs_error ipc_call(ipc_cap_t cap, uint32_t op, const void *req,
                  uint32_t req_len, void *rep, uint32_t rep_len);
cs_error ipc_call_oneway(ipc_cap_t cap, uint32_t op, const void *req,
                         uint32_t req_len);
bool ipc_cap_is_valid(ipc_cap_t cap);
cs_error ipc_region_create(uint32_t size, ipc_cap_t *out_cap);
cs_error ipc_region_map(ipc_cap_t cap, void **out_ptr, uint32_t *out_len);
bool ipc_region_cap_validate(ipc_cap_t cap, uint32_t max_len);
#endif
"""

HARNESS_C = r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "test.h"

/* Stub transport: records the last call instead of entering the kernel. */
static ipc_cap_t last_cap;
static uint32_t last_op;
static uint32_t last_req_len;
static uint32_t last_rep_len;

cs_error ipc_call(ipc_cap_t cap, uint32_t op, const void *req,
                  uint32_t req_len, void *rep, uint32_t rep_len) {
    last_cap = cap;
    last_op = op;
    last_req_len = req_len;
    last_rep_len = rep_len;
    if (op == TEST_OP_ADD) {
        const test_add_req_t *r = (const test_add_req_t *)req;
        test_add_rep_t *p = (test_add_rep_t *)rep;
        p->sum = (uint32_t)(r->a + r->b);
        return CS_OK;
    }
    return CS_DNE;
}

/* External server handlers referenced by the generated dispatch table. */
static int add_calls;
static uint32_t last_ctx_value;
cs_error test_handle_add(void *ctx, const test_add_req_t *req, test_add_rep_t *rep) {
    add_calls++;
    last_ctx_value = *(const uint32_t *)ctx;
    rep->sum = req->a + req->b;
    return CS_OK;
}

cs_error test_handle_ping(void *ctx, const test_ping_req_t *req, test_ping_rep_t *rep) {
    (void)ctx;
    (void)req;
    rep->reserved = 1;
    return CS_OK;
}

int main(void) {
    /* Client stub: NULL checks. */
    test_add_req_t req = {0};
    test_add_rep_t rep = {0};
    assert(test_add(7, NULL, &rep) == CS_INVALIDARG);
    assert(test_add(7, &req, NULL) == CS_INVALIDARG);
    req.a = 2;
    req.b = 3;
    assert(test_add(7, &req, &rep) == CS_OK);
    assert(rep.sum == 5);
    assert(last_cap == 7);
    assert(last_op == TEST_OP_ADD);
    assert(last_req_len == sizeof(test_add_req_t));
    assert(last_rep_len == sizeof(test_add_rep_t));

    /* Dispatch table shape. */
    assert(TEST_DISPATCH_COUNT == 2);
    assert(test_dispatch[0].op == TEST_OP_ADD);
    assert(test_dispatch[0].req_size == sizeof(test_add_req_t));
    assert(test_dispatch[0].rep_size == sizeof(test_add_rep_t));
    assert(test_dispatch[1].op == TEST_OP_PING);

    /* Wrapper size checking and forwarding. */
    uint32_t ctx = 42;
    test_add_req_t wreq = {4, 5};
    test_add_rep_t wrep = {0};
    assert(test_dispatch[0].handler(&ctx, NULL, sizeof(wreq), &wrep, sizeof(wrep)) == CS_INVALIDARG);
    assert(test_dispatch[0].handler(&ctx, &wreq, sizeof(wreq), NULL, sizeof(wrep)) == CS_INVALIDARG);
    assert(test_dispatch[0].handler(&ctx, &wreq, sizeof(wreq) - 1, &wrep, sizeof(wrep)) == CS_INVALIDARG);
    assert(test_dispatch[0].handler(&ctx, &wreq, sizeof(wreq), &wrep, sizeof(wrep) + 1) == CS_INVALIDARG);
    assert(add_calls == 0);
    assert(test_dispatch[0].handler(&ctx, &wreq, sizeof(wreq), &wrep, sizeof(wrep)) == CS_OK);
    assert(add_calls == 1);
    assert(last_ctx_value == 42);
    assert(wrep.sum == 9);

    /* Empty-struct op still round-trips through its wrapper. */
    test_ping_req_t preq = {0};
    test_ping_rep_t prep = {0};
    assert(test_ping(9, &preq, &prep) == CS_DNE); /* transport only knows ADD */
    assert(test_dispatch[1].handler(&ctx, &preq, sizeof(preq), &prep, sizeof(prep)) == CS_OK);
    assert(prep.reserved == 1);

    return 0;
}
"""


EXTENDED_HARNESS_C = r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "io.h"

static uint32_t last_op;
static uint32_t last_req_len;
static int oneway_calls;

bool ipc_cap_is_valid(ipc_cap_t cap) {
    return cap == (ipc_cap_t)1 || cap == (ipc_cap_t)2;
}

bool ipc_region_cap_validate(ipc_cap_t cap, uint32_t max_len) {
    return (cap == (ipc_cap_t)1 || cap == (ipc_cap_t)2) && max_len <= 128;
}

cs_error ipc_call_oneway(ipc_cap_t cap, uint32_t op, const void *req,
                         uint32_t req_len) {
    (void)cap;
    (void)req;
    last_op = op;
    last_req_len = req_len;
    return CS_OK;
}

cs_error ipc_call(ipc_cap_t cap, uint32_t op, const void *req,
                  uint32_t req_len, void *rep, uint32_t rep_len) {
    (void)cap;
    last_op = op;
    last_req_len = req_len;
    if (op == IO_OP_SHARE) {
        const io_share_req_t *r = (const io_share_req_t *)req;
        io_share_rep_t *p = (io_share_rep_t *)rep;
        assert(rep_len == sizeof(*p));
        p->data.cap = (ipc_cap_t)1;
        p->data.len = r->buf.len == 77 ? 129 : r->buf.len;
        p->data.max_len = 128;
        p->sum = r->buf.len;
        return CS_OK;
    }
    return CS_DNE;
}

cs_error io_handle_notify(void *ctx, const io_notify_req_t *req) {
    (void)ctx;
    (void)req;
    oneway_calls++;
    return CS_OK;
}

cs_error io_handle_share(void *ctx, const io_share_req_t *req,
                         io_share_rep_t *rep) {
    (void)ctx;
    rep->data.cap = (ipc_cap_t)1;
    rep->data.len = req->buf.len;
    rep->data.max_len = 128;
    rep->sum = req->buf.len;
    return CS_OK;
}

int main(void) {
    io_notify_req_t nreq = { .ep = (ipc_cap_t)1, .v = 9 };
    assert(io_notify(5, &nreq) == CS_OK);
    assert(last_op == IO_OP_NOTIFY);
    assert(last_req_len == sizeof(nreq));
    assert(io_notify(5, NULL) == CS_INVALIDARG);
    assert(io_dispatch[0].rep_size == 0);
    assert(io_dispatch[0].oneway == 1);
    nreq.ep = (ipc_cap_t)99;
    assert(io_notify(5, &nreq) == CS_INVALIDARG);
    assert(io_dispatch[0].handler(NULL, &nreq, sizeof(nreq), NULL, 0) == CS_INVALIDARG);
    nreq.ep = (ipc_cap_t)1;

    io_share_req_t sreq;
    memset(&sreq, 0, sizeof(sreq));
    sreq.buf.cap = (ipc_cap_t)2;
    sreq.buf.len = 10;
    sreq.buf.max_len = 64;
    io_share_rep_t srep = {0};
    assert(io_share(6, &sreq, &srep) == CS_OK);
    assert(srep.sum == 10);
    assert(srep.data.len == 10);
    assert(io_dispatch[1].handler(NULL, &sreq, sizeof(sreq), &srep, sizeof(srep)) == CS_OK);

    sreq.buf.len = 65;
    assert(io_share(6, &sreq, &srep) == CS_INVALIDARG);
    assert(io_dispatch[1].handler(NULL, &sreq, sizeof(sreq), &srep, sizeof(srep)) == CS_INVALIDARG);
    sreq.buf.len = 10;
    sreq.buf.max_len = 5;
    assert(io_share(6, &sreq, &srep) == CS_INVALIDARG);
    sreq.buf.max_len = 64;
    sreq.buf.cap = IPC_CAP_INVALID;
    assert(io_share(6, &sreq, &srep) == CS_INVALIDARG);
    sreq.buf.cap = (ipc_cap_t)99;
    assert(io_share(6, &sreq, &srep) == CS_INVALIDARG);
    sreq.buf.cap = (ipc_cap_t)2;
    sreq.buf.len = 77; /* stub returns out-of-bounds out shared buffer */
    assert(io_share(6, &sreq, &srep) == CS_INVALIDARG);

    assert(io_dispatch[0].handler(NULL, &nreq, sizeof(nreq), NULL, 0) == CS_OK);
    assert(oneway_calls == 1);
    assert(io_dispatch[0].handler(NULL, &nreq, sizeof(nreq), &srep, sizeof(srep)) == CS_INVALIDARG);
    return 0;
}
"""


@unittest.skipUnless(shutil.which("gcc"), "gcc not available")
class CompileSmokeTest(unittest.TestCase):


    def test_generated_code_compiles_and_runs(self):
        idl = """\
        interface test version 1 {
            op add(in u32 a, in u32 b, out u32 sum);
            op ping();
        }
        """
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            gen = root / "gen"
            inc = root / "include"
            (gen).mkdir()
            (inc / "cardinal").mkdir(parents=True)
            (inc / "SysIPC").mkdir(parents=True)
            (inc / "cardinal" / "cs_error.h").write_text(STUB_CS_ERROR_H)
            (inc / "SysIPC" / "ipc.h").write_text(STUB_IPC_H)

            iface = root / "test.iface"
            iface.write_text(idl)
            header = gen / "test.h"
            source = gen / "test.c"
            self.assertEqual(
                dispatchgen.main(
                    [str(iface), "--header", str(header), "--source", str(source)]
                ),
                0,
            )
            harness = root / "harness.c"
            harness.write_text(HARNESS_C)
            exe = root / "run_tests"

            compile_proc = subprocess.run(
                [
                    "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(inc), "-I", str(gen),
                    str(source), str(harness), "-o", str(exe),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(compile_proc.returncode, 0, compile_proc.stderr)

            run_proc = subprocess.run(
                [str(exe)], capture_output=True, text=True, check=False
            )
            self.assertEqual(run_proc.returncode, 0, run_proc.stderr)

    def test_extended_idl_compiles_and_runs(self):
        idl = """\
        interface io version 1 {
            op notify(in cap ep, in u32 v) oneway;
            op share(in shared bytes buf[64], out shared bytes data[128], out u32 sum);
        }
        """
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            gen = root / "gen"
            inc = root / "include"
            gen.mkdir()
            (inc / "cardinal").mkdir(parents=True)
            (inc / "SysIPC").mkdir(parents=True)
            (inc / "cardinal" / "cs_error.h").write_text(STUB_CS_ERROR_H)
            (inc / "SysIPC" / "ipc.h").write_text(STUB_IPC_H)
            iface = root / "io.iface"
            iface.write_text(idl)
            header = gen / "io.h"
            source = gen / "io.c"
            self.assertEqual(
                dispatchgen.main(
                    [str(iface), "--header", str(header), "--source", str(source)]
                ),
                0,
            )
            self.assertIn("ipc_cap_is_valid(", source.read_text())
            self.assertIn('_Static_assert(sizeof(io_notify_req_t) ==', header.read_text())
            harness = root / "harness.c"
            harness.write_text(EXTENDED_HARNESS_C)
            exe = root / "run_ext"
            compile_proc = subprocess.run(
                [
                    "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(inc), "-I", str(gen),
                    str(source), str(harness), "-o", str(exe),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(compile_proc.returncode, 0, compile_proc.stderr)
            run_proc = subprocess.run(
                [str(exe)], capture_output=True, text=True, check=False
            )
            self.assertEqual(run_proc.returncode, 0, run_proc.stderr)


if __name__ == "__main__":
    unittest.main()
