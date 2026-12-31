"""Unit tests and an optional real Clang integration test for method deltas."""
import os
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from MethodIncremental.Source import Fallback, Scope, read_body


def index_for(text):
    rows = []
    for name in (b"First", b"Second"):
        identifier = text.index(name)
        start = text.rindex(b"int ", 0, identifier)
        body = text.index(b"{", identifier)
        line = text.count(b"\n", 0, start) + 1
        rows.append(f"Panel\t{name.decode()}\t{start}\t{identifier}\t{body}\t"
                    f"{body + len(read_body(text, body))}\t{line}\tint () const")
    log = f"record-boundary Panel {text.index(b'Panel')} {text.index(b'};')}\n"
    return "\n".join(rows), log


class ScopeTests(unittest.TestCase):
    source = (b"#if WITH_EDITOR\nstruct Panel {\n int First() const { return 1; }\n"
              b" int Second() const { return 2; }\n};\nint OnlyLater();\n#endif\n")

    def setUp(self):
        self.index, self.log = index_for(self.source)
        self.scope = Scope(self.source, self.index, self.log)

    def test_context_ends_at_owner(self):
        self.assertNotIn(b"OnlyLater", self.scope.prefix)
        self.assertTrue(self.scope.prefix.endswith(b"};\n#endif\n"))
        self.assertEqual(set(self.scope.methods), {"Panel::First", "Panel::Second"})

    def test_body_split_and_line_mapping(self):
        edit = self.source.replace(b"return 1;", b'/* } */\n if (true) { return "}{"[0]; }')
        with self.assertRaises(Fallback):
            self.scope.split(edit)
        edit = self.source.replace(b"return 1;", b'/* } */\n if (true) { return 12; } return 3;')
        parts = self.scope.split(edit)
        self.assertEqual(parts["Panel::Second"][0].line, 5)
        self.assertEqual(parts["Panel::Second"][1], b"{ return 2; }")
        m, body = parts["Panel::First"]
        self.assertIn(b"int Panel::First() const", m.fragment(self.source, body, Path("sample.cpp")))

    def test_unstable_or_ambiguous_edits_request_full_build(self):
        for token in (b"static int x;", b"thread_local int y;", b"#include <x>", b"[]{}();",
                      b"__COUNTER__", b"struct Local {};", b"/*", b"return 1;\\\n", b'R"(})"'):
            with self.subTest(token=token), self.assertRaises(Fallback):
                self.scope.split(self.source.replace(b"return 1;", token))
        for edit in (b"int GetTypeHash(int);\n" + self.source,
                     self.source.replace(b"Second()", b"Second(int a)"),
                     self.source + b"int extra;\n", self.source.replace(b"WITH_EDITOR", b"OTHER")):
            with self.subTest(edit=edit), self.assertRaises(Fallback):
                self.scope.split(edit)

    def test_rejects_line_dependent_expansion_after_shift(self):
        scope = Scope(self.source, self.index, self.log + "source-sensitive __LINE__ 6\n")
        with self.assertRaises(Fallback):
            scope.split(self.source.replace(b"return 1;", b"\nreturn 1;"))

    def test_rejects_corrupted_index(self):
        with self.assertRaises(Fallback):
            Scope(self.source, self.index.replace("First", "Missing"), self.log)


@unittest.skipUnless(os.name == "nt" and os.getenv("UECLING_TEST_METHOD_COMPILER"),
                     "set UECLING_TEST_METHOD_COMPILER to the built method compiler")
class MethodCompilerTests(unittest.TestCase):
    def test_alternating_edits_cached_objects_and_rejections(self):
        from MethodIncremental import Session
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            source = d / "panel.cpp"
            header = d / "context.h"
            header.write_bytes(b"#pragma once\n#define VALUE 4\n")
            flags = d / "clang.rsp"
            flags.write_text("clang --no-default-config -nostdinc -std=c++20 -fno-exceptions "
                             "-O0 -gcodeview -g -c\n", encoding="utf8")
            base = (b'#include "context.h"\n'
                    b'template<int N> int Add(int x) { return N+x; }\n'
                    b'struct Panel {\n int First() const { return VALUE; }\n'
                    b' int Second() const { return First() + 1; }\n};\n'
                    b'extern "C" __declspec(dllexport) int Run() { return Panel{}.Second(); }\n')
            source.write_bytes(base)
            with Session(os.environ["UECLING_TEST_METHOD_COMPILER"], flags, source,
                         d / "output", use_journal=False) as s:
                one = base.replace(b"return VALUE;", b"return Add<7>(VALUE);")
                source.write_bytes(one)
                a = s.update()
                self.assertEqual(a.compiled, ("Panel::First",))
                source.write_bytes(one.replace(b"+ 1", b"+ 11"))
                b = s.update()
                self.assertEqual(b.compiled, ("Panel::Second",))
                self.assertEqual(b.cached, ("Panel::First",))
                self.assertEqual(a.objects[0], b.objects[0])
                with self.assertRaises(Fallback):
                    s.verify(a)
                source.write_bytes(base.replace(b"return VALUE;", b"return does_not_exist;"))
                with self.assertRaises(Fallback):
                    s.update()
                source.write_bytes(one)
                self.assertEqual(s.update().objects, a.objects)
                source.write_bytes(b"int Other();\n" + one)
                with self.assertRaises(Fallback):
                    s.update()
                source.write_bytes(one)
                header.write_bytes(header.read_bytes().replace(b"4", b"5"))
                with self.assertRaises(Fallback):
                    s.update()


if __name__ == "__main__":
    unittest.main()
