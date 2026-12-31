"""Project session handoff, full rebase and rollback on a real Win64 method compiler."""

import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from MethodIncremental.Project import ProjectSession
from MethodIncremental import Fallback


@unittest.skipUnless(os.name == "nt" and os.getenv("UECLING_TEST_METHOD_COMPILER"),
                     "set UECLING_TEST_METHOD_COMPILER to the built method compiler")
class ProjectMethodTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        project = root / "Game.uproject"
        project.write_bytes(b"{}")
        self.source = root / "Panel.cpp"
        self.header = root / "Element.h"
        self.header.write_bytes(b"struct Element { int X[1]; };\n")
        self.base = (
            b'#include "Element.h"\n'
            b'template<class T> struct Score { enum { Value = sizeof(T) }; };\n'
            b'struct Panel {\n'
            b' int First() const { return Score<Element>::Value + 1; }\n'
            b' int Second() const { return First() + 2; }\n'
            b'};\n'
            b'extern "C" __declspec(dllexport) int Invoke() { return Panel{}.Second(); }\n'
        )
        self.source.write_bytes(self.base)
        self.env = dict(identity="first", arguments=(
            "--no-default-config -nostdinc -std=c++20 -fno-exceptions -O0 -gcodeview -g "
            "-fno-implicit-modules -fno-implicit-module-maps").split(),
                        pcm=[], libraries=[], method_inputs=[])
        prep = patch("MethodIncremental.Project.prepare", return_value=self.env)
        self.prepare = prep.start()
        self.addCleanup(prep.stop)
        compiler = os.environ["UECLING_TEST_METHOD_COMPILER"]
        self.p = ProjectSession(compiler, project, compiler, self.source, root / "objects", jobs=1)
        self.addCleanup(self.p.close)

    def build(self):
        q = self.p.stage()
        self.p.accept(q)
        return q

    def test_alternating_methods_header_and_new_specialization(self):
        a = self.build()
        self.assertTrue(self.prepare.call_args.kwargs["method_codegen"])
        self.assertEqual((a.generation, a.reason), (1, "initial"))
        first = self.base.replace(b"+ 1", b"+ 3")
        self.source.write_bytes(first)
        b = self.build()
        self.assertFalse(b.replace_base)
        self.assertEqual(b.revision.compiled, ("Panel::First",))
        self.source.write_bytes(first.replace(b"+ 2", b"+ 4"))
        c = self.build()
        self.assertIs(a.session, c.session)
        self.assertEqual(c.revision.cached, ("Panel::First",))
        self.assertEqual(c.revision.compiled, ("Panel::Second",))
        stamp = self.header.stat()
        self.header.write_bytes(self.header.read_bytes().replace(b"[1]", b"[2]"))
        os.utime(self.header, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        d = self.build()
        self.assertTrue(d.replace_base)
        self.assertEqual(d.generation, 2)
        self.assertTrue(a.session.closed)
        self.source.write_bytes(first.replace(b"struct Panel",
                                b"template<> struct Score<Element> { enum { Value = 42 }; };\nstruct Panel"))
        e = self.build()
        self.assertTrue(e.replace_base)
        self.assertEqual(e.generation, 3)
        self.assertFalse(e.revision.objects)
        self.assertTrue(d.session.closed)

    def test_failure_discard_revalidation_and_retry(self):
        a = self.build()
        self.source.write_bytes(self.base.replace(b"+ 1", b"+ no_such_var"))
        with self.assertRaisesRegex(Fallback, "compiler rejected"):
            self.p.stage()
        self.assertIsNone(self.p.pending)
        self.assertEqual(self.p.serial, 1)
        self.assertIs(self.p.active, a)
        self.source.write_bytes(b"void NewOverload();\n" + self.base)
        candidate = self.p.stage()
        with self.assertRaises(Fallback):
            self.p.stage()
        with self.assertRaisesRegex(Fallback, "host rejected"):
            self.p.accept(candidate, publish=lambda _candidate: False)
        self.assertTrue(candidate.session.closed)
        self.assertIs(self.p.active, a)
        self.assertFalse(a.session.closed)
        self.source.write_bytes(self.base.replace(b"+ 1", b"+ 3"))
        b = self.p.stage()
        self.source.write_bytes(self.base.replace(b"+ 1", b"+ 4"))
        with self.assertRaisesRegex(Fallback, "newer source"):
            self.p.accept(b, publish=lambda _candidate: self.fail("published stale edit"))
        self.assertIs(self.p.active, a)
        retry = self.p.stage()
        self.env["identity"] = "second"
        with self.assertRaisesRegex(Fallback, "native environment changed"):
            self.p.accept(retry, publish=lambda _candidate: self.fail("used stale PCMs"))
        self.assertIs(self.p.active, a)
        self.assertIsNone(self.p.pending)
        good = self.build()
        self.assertEqual(good.reason, "native environment changed")
        self.assertTrue(a.session.closed)
        self.assertIs(self.p.active, good)
        with self.assertRaises(Fallback):
            self.p.accept(good)

    def test_immediate_delivery_checks_profile_once_after_a_delta(self):
        a = self.p.build()
        self.assertEqual(self.prepare.call_count, 2)
        self.source.write_bytes(self.base.replace(b"+ 1", b"+ 5"))
        b = self.p.build()
        self.assertIs(b.session, a.session)
        self.assertEqual(self.prepare.call_count, 3)
        self.assertEqual(b.revision.compiled, ("Panel::First",))
        with patch("MethodIncremental.Project.prepare", side_effect=OSError("lost target")):
            with self.assertRaisesRegex(OSError, "lost target"):
                self.p.build()
        self.assertIsNone(self.p.pending)
        self.assertIs(self.p.active, b)
        self.env["identity"] = "second"
        replacement = self.p.build()
        self.assertTrue(replacement.replace_base)
        self.assertEqual(replacement.generation, 2)
        self.assertFalse(replacement.revision.objects)
        self.assertTrue(a.session.closed)

    def test_mismatched_codegen_flags_rejected_before_compilation(self):
        self.env["arguments"].remove("-fno-exceptions")
        with self.assertRaisesRegex(Fallback, "invalid method PCM profile"):
            self.p.stage()
        self.assertIsNone(self.p.pending)
        self.assertEqual(self.p.serial, 0)


if __name__ == "__main__":
    unittest.main()
