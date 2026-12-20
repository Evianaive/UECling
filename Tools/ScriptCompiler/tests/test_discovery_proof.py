"""Neither unchanged headers nor unchanged directive spellings prove a body edit safe."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from DiscoveryProof import accept_witness, lookup_prefix, write_witness


class DiscoveryProofTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.main = Path(temp.name) / "Main.cpp"
        self.paths = {"witness": self.main.with_suffix(".witness.json")}
        self.prefix = b'#include "Gate.h"\r\n'

    def seed(self, body, numbers=(), names=("INDIRECT", "CALL", "SELECT")):
        self.main.write_bytes(self.prefix + body)
        positions = [len(self.prefix) + body.index(s) for s in numbers]
        proof = dict(forbidden=[], macros=names, numbers=positions)
        write_witness(self.paths["witness"], self.main, self.prefix.decode(), proof)
        self.assertTrue(accept_witness(self.paths, self.main))

    def edit(self, body):
        self.main.write_bytes(self.prefix + body)
        return accept_witness(self.paths, self.main)

    def test_terminal_statement_has_no_macro_names(self):
        self.seed(b"int a = 1;\r\n")
        self.assertTrue(self.edit(b"int b = Target->Foo(2);\r\n"))
        for new in (b"INDIRECT;\r\n", b"CALL(X);\r\n", b"SELECT(2);\r\n",
                    b"/* comment */ return 2;\r\n", b"return \\u1234;\r\n", b"int \0;\r\n"):
            self.assertFalse(self.edit(new), new)

    def test_keeps_macro_arguments_and_replaces_only_observed_numbers(self):
        self.seed(b'CALL("1"); SELECT(1); return 340;\n', [b"340"])
        self.assertTrue(self.edit(b'CALL("1"); SELECT(1); return 21;\n'))
        for new in (b'CALL("2"); SELECT(1); return 340;\n', b'CALL("1"); SELECT(2); return 340;\n',
                    b'CALL("1"); SELECT(1); return 1u;\n', b'CALL("1"); SELECT(1); return 1e2;\n',
                    b'CALL("1"); SELECT(1); return 012;\n', b'CALL("1"); SELECT(1); return 0xFF;\n'):
            self.assertFalse(self.edit(new), new)

    def test_multiline_argument_and_new_call_on_the_next_line(self):
        self.seed(b"CALL(\nint a;\n);\n")
        self.assertFalse(self.edit(b"CALL(\nint b;\n);\n"))
        self.seed(b"CALL\nint a;\n")
        self.assertFalse(self.edit(b"CALL\n();\n"))

    def test_utf8_comments_and_strings_keep_identifier_boundaries(self):
        self.seed('// 说明\nconst char *s = "标题";\n'.encode())
        self.assertTrue(self.edit('// 说明\nreturn f("新标题"); // 试用\n'.encode()))
        for value in ("生效;", "CALL(1);", 'f("你好"); INDIRECT;'):
            self.assertFalse(self.edit(("// 说明\n" + value + "\n").encode()))
        self.assertFalse(self.edit('// 说明\n'.encode() + b'return "\xff";\n'))

    def test_invalid_witness_or_different_prefix_is_a_miss(self):
        self.seed(b"int n;\n")
        self.main.write_bytes(b'\xef\xbb\xbf' + self.prefix + b"int x;\n")
        self.assertFalse(accept_witness(self.paths, self.main))
        self.paths["witness"].write_bytes(b"{")
        self.assertFalse(self.edit(b"int x;\n"))
        self.paths["witness"].unlink()
        self.assertFalse(self.edit(b"int x;\n"))

    def test_prior_numbers_need_final_spelled_tokens(self):
        data = (self.prefix + b"int foo() {return 120;}\nint y=TEST(1);\n"
                b'#include "Second.h"\n')
        self.main.write_bytes(data)
        proof = dict(numbers=[data.index(b"120")], macros=["TEST"])
        write_witness(self.paths["witness"], self.main, data.decode(), proof)
        candidate = data.replace(b"120", b"3456")
        self.assertEqual(lookup_prefix(data.decode()), lookup_prefix(candidate.decode()))
        self.main.write_bytes(candidate)
        self.assertTrue(accept_witness(self.paths, self.main))
        for change in (b"TEST(2)", b"TEST(42)", b"TEST(__COUNTER__)"):
            self.main.write_bytes(candidate.replace(b"TEST(1)", change))
            self.assertFalse(accept_witness(self.paths, self.main))
        self.assertNotEqual(lookup_prefix("#define A 1\n"), lookup_prefix("#define A 2\n"))
        self.assertNotEqual(lookup_prefix("#if 1\n"), lookup_prefix("#if 0\n"))
        self.assertNotEqual(lookup_prefix('#include "1.h"\n'), lookup_prefix('#include "2.h"\n'))

    def test_lookups_do_not_coarsen_generated_or_whole_sources(self):
        for x in (None, "source:123", "registration:123", "#include <new>\n"):
            self.assertEqual(x, lookup_prefix(x))

    def test_appends_need_an_unchanged_file_and_a_confirmed_terminator(self):
        base = b"int GetOld() { return 12; }\r\n"
        new = b"static int GetNew() { return GetOld() + 2; }\r\n"
        self.seed(base)
        self.assertFalse(self.edit(base + new), "old companion")
        self.main.write_bytes(self.prefix + base)
        proof = dict(forbidden=[], macros=["CHANGE"], numbers=[], terminator=len(self.prefix + base.rstrip()))
        write_witness(self.paths["witness"], self.main, self.prefix.decode(), proof)
        self.assertTrue(self.edit(base + new))
        self.assertTrue(self.edit(base + b"float A;\n" + new))
        self.assertFalse(self.edit(base.replace(b"12", b"10") + new))
        for s in (b"CHANGE();", b"int a=__COUNTER__;", b"import Foo;", b"export module Foo;",
                  b"#include <X>", b"// x\nint a;", b"int a=1\\\n2;", b"int a=0;/* hi */",
                  b'const char* v = "hi";', b"f(); _Pragma(x);", b"asm { x }", b"int a;\0"):
            self.assertFalse(self.edit(base + s + b"\n"), s)

    def test_appending_cannot_complete_a_pending_token_across_lines(self):
        new = b"int Next;\n"
        for before in (b"int v; /* } */\n", b"int v; MAYBE\n", b"int v; //comment\n"):
            self.main.write_bytes(self.prefix + before)
            proof = dict(forbidden=[], macros=["MAYBE"], numbers=[], terminator=len(self.prefix + b"int v;"))
            write_witness(self.paths["witness"], self.main, self.prefix.decode(), proof)
            self.assertFalse(self.edit(before + new))
        self.main.write_bytes(self.prefix + b"int v;")
        write_witness(self.paths["witness"], self.main, self.prefix.decode(), proof)
        self.assertTrue(self.edit(b"int v;\n" + new))
        self.assertFalse(self.edit(b"int v; " + new))

    def test_undefined_names_are_only_safe_after_the_last_token(self):
        base = b"int v;\n"
        content = self.prefix + base
        self.main.write_bytes(content)
        proof = dict(forbidden=[], macros=["static", "LIVE"], undefined_at_end=["static"],
                     numbers=[], terminator=len(content.rstrip()))
        write_witness(self.paths["witness"], self.main, self.prefix.decode(), proof)
        self.assertTrue(self.edit(base + b"static int w;\n"))
        self.assertFalse(self.edit(base + b"static int w = LIVE;\n"))
        self.assertFalse(self.edit(b"static int v;\n"))
        self.main.write_bytes(content)
        proof.pop("undefined_at_end")
        write_witness(self.paths["witness"], self.main, self.prefix.decode(), proof)
        self.assertFalse(self.edit(base + b"static int w;\n"))

    def test_missing_or_fallback_proof_never_validates_a_changed_body(self):
        body = b"int good;\n"
        self.main.write_bytes(self.prefix + body)
        self.assertFalse(accept_witness({}, self.main))
        write_witness(self.paths["witness"], self.main, self.prefix.decode(), None)
        self.assertTrue(self.edit(body))
        self.assertFalse(self.edit(b"int value = TWO_ARGS(42);\n"))
        self.assertFalse(self.edit(body + b"int X;\n"))

    def test_poisoned_names_are_forbidden_even_after_undef(self):
        body = b"int good;\n"
        content = self.prefix + body
        self.main.write_bytes(content)
        proof = dict(numbers=[], macros=["Old"], forbidden=["Never", "Old"],
                     undefined_at_end=["Old"], terminator=len(content.rstrip()))
        write_witness(self.paths["witness"], self.main, self.prefix.decode(), proof)
        self.assertTrue(self.edit(b"int fresh;\n"))
        self.assertTrue(self.edit(body + b"int fresh;\n"))
        for name in (b"Old", b"Never"):
            for old in (b"", body):
                self.assertFalse(self.edit(old + b"int " + name + b";\n"))

    def test_legacy_name_evidence_allows_only_confirmed_numbers(self):
        body = b"int good = 10;\n"
        content = self.prefix + body
        self.main.write_bytes(content)
        proof = dict(numbers=[content.index(b"10")], macros=[], terminator=len(content.rstrip()))
        write_witness(self.paths["witness"], self.main, self.prefix.decode(), proof)
        self.assertTrue(self.edit(b"int good = 107;\n"))
        self.assertFalse(self.edit(b"int forbidden = 10;\n"))
        self.assertFalse(self.edit(body + b"int forbidden;\n"))
