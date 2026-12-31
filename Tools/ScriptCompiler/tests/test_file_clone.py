"""Win64. Set UECLING_TEST_WORKER and UECLING_TEST_CLONE_WORKER for the native test."""

import json
import os
from pathlib import Path
import re
import sys
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import Build, build_plan, digest, read_dependencies, write_clone_response
from FileClone import FileClone, FileDiagnostic


class FileCloneTests(unittest.TestCase):
    @unittest.skipUnless(os.getenv("UECLING_TEST_CLONE_WORKER"), "Set the Win64 clone Worker")
    def test_large_object_uses_private_staging_and_the_same_parent_can_continue(self):
        with tempfile.TemporaryDirectory() as tmp, FileClone() as slot:
            root = Path(tmp).resolve()
            src, header = root / "File.cpp", root / "base.h"
            header.write_text("#pragma once\n")
            src.write_text("unsigned char Large[8 * 1024 * 1024 + 1] = {42};\n")
            build = SimpleNamespace(cache=root, directory=root, global_inputs=[], regular_files=(),
                                    environment=os.environ.copy(), report=Mock(),
                                    snapshot=lambda paths: {str(p): digest(p) for p in paths})
            slot.prepare(build, Path(os.environ["UECLING_TEST_CLONE_WORKER"]), header,
                         ["clang", "--no-default-config", "-nostdinc", "-std=c++20"], {},
                         write_clone_response, read_dependencies)
            pid = slot.process.pid
            for mode in ("large", "collision", "small"):
                folder = root / mode
                folder.mkdir()
                staged = folder / "clone.obj.part"
                if mode == "collision":
                    staged.write_bytes(b"stale")
                if mode == "small":
                    src.write_text("int Small() { return 17; }\n")
                slot.dispatch(src, folder)
                result = slot.wait(folder / "clone-result", 60)
                self.assertEqual(len(result), 8)
                self.assertEqual(int(result[1]), pid)
                obj, deps = folder / "clone.obj", folder / "clone.d"
                note = folder / "clone-transfer"
                if mode == "collision":
                    self.assertEqual(result[0], "22")
                    self.assertIn("transfer=failed", note.read_text())
                    self.assertFalse(obj.exists() or deps.exists())
                    self.assertEqual(staged.read_bytes(), b"stale")
                    continue
                self.assertEqual(result[0], "0")
                self.assertFalse(staged.exists())
                self.assertTrue({src, header} <= read_dependencies(deps, root))
                if mode == "large":
                    self.assertGreater(obj.stat().st_size, 8 << 20)
                    self.assertEqual(note.read_text().strip(),
                                     f"oversize=obj obj_bytes={obj.stat().st_size} obj_limit={8 << 20} "
                                     f"dep_bytes={deps.stat().st_size} dep_limit={1 << 20} transfer=staged")
                else:
                    self.assertLess(obj.stat().st_size, 8 << 20)
                    self.assertFalse(note.exists())

    def test_transfer_note_cannot_authorize_a_failed_or_incomplete_clone(self):
        for code, note, complete in (("22", False, True), ("22", True, True),
                                     ("0", True, False), ("0", True, True), ("0", False, True)):
            with self.subTest(code=code, note=note, complete=complete), tempfile.TemporaryDirectory() as tmp:
                folder = Path(tmp)
                src, header = folder / "Body.cpp", folder / "Header.h"
                obj, deps = folder / "Body.obj", folder / "deps.d"
                replies = []
                build = SimpleNamespace(directory=folder, regular_files=(), report=replies.append)
                slot = FileClone()
                slot.process = Mock(pid=11)
                slot.wait = Mock(return_value=[code, "11", "12", "0", "1", "2", "3", "6"])
                (folder / "clone.d").write_text("dependencies")
                if complete:
                    (folder / "clone.obj").write_bytes(b"test")
                if note:
                    (folder / "clone-transfer").write_text("oversize=obj obj_bytes=9000000 transfer=staged\n")
                result = slot.receive(build, header, [], src, obj, deps, lambda *_: {src, header})
                success = code == "0" and complete
                self.assertEqual(result, {src, header} if success else None)
                self.assertEqual(obj.exists(), success)
                self.assertEqual(deps.exists(), success)
                if note:
                    self.assertIn("oversize=obj obj_bytes=9000000", replies[0])
                elif code == "22":
                    self.assertIn("oversize=unknown", replies[0])
                else:
                    self.assertEqual(len(replies), 1)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER") and os.getenv("UECLING_TEST_CLONE_WORKER"),
                         "Set the Win64 Worker and clone Worker paths")
    def test_implementation_only_import_warms_missing_modules(self):
        # A reflection input may have warmed only Core. The authored .cpp can
        # pull in a second module through an ordinary script helper header.
        with tempfile.TemporaryDirectory() as tmp, FileClone() as parent, \
                patch.object(Build, "typed_clones", True, create=True):
            root = Path(tmp).resolve()
            src = root / "Script files"
            src.mkdir()
            (src / "module.modulemap").write_text(
                'module Core { header "Core.h" export * }\nmodule UI { header "Widget.h" export * }\n')
            (src / "Core.h").write_text("#pragma once\nconstexpr int N = 11;\n")
            (src / "Widget.h").write_text('#pragma once\n#include "Core.h"\nconstexpr int Size = N+31;\n')
            (src / "Helper.h").write_text('#include "Widget.h"\n')
            (src / "Empty.h").write_text("#pragma once\n")
            (src / "Header.cpp").write_text('#include "Core.h"\nint meta(){return N;}\n')
            body = src / "Impl.cpp"
            body.write_text('#include "Helper.h"\nint body(){return Size;}\n')
            plan = root / "plan.json"
            nodes = [dict(id=n, source=n+".cpp", include_dirs=["."], header_module_map="module.modulemap",
                          arguments=["-std=c++20"]) for n in ("Header", "Impl")]
            plan.write_text(json.dumps(dict(
                version=1, directory=str(src), cache=str(root / "cache with spaces"), objects=nodes,
                worker=os.environ["UECLING_TEST_WORKER"],
                win64_clone=dict(worker=os.environ["UECLING_TEST_CLONE_WORKER"], header="Empty.h", objects=["Impl"]))))
            log = []
            first = build_plan(plan, None, None, log.append, parent)["objects"]
            self.assertTrue(any("building cold module UI " in line for line in log), log)
            cache = root / "cache with spaces/pcm"
            modules = {f: f.stat().st_mtime_ns for f in cache.rglob("*.pcm")}
            self.assertEqual(len(modules), 2)
            body.write_text('#include "Helper.h"\nint body(){return Size + 1;}\n')
            log.clear()
            second = build_plan(plan, None, None, log.append, parent)["objects"]
            self.assertEqual(first["Header"], second["Header"])
            self.assertNotEqual(first["Impl"], second["Impl"])
            self.assertTrue(any("file clone Impl.obj" in line for line in log), log)
            # Direct Core import followed by an indirect import from UI used
            # to load the very same PCM under two different Win64 spellings.
            body.write_text('#include "Core.h"\n#include "Helper.h"\nint body(){return Size + N;}\n')
            log.clear()
            build_plan(plan, None, None, log.append, parent)
            self.assertTrue(any("file clone Impl.obj" in line for line in log), log)
            self.assertFalse(any("building cold" in line or "fallback" in line for line in log), log)
            self.assertEqual({f: f.stat().st_mtime_ns for f in cache.rglob("*.pcm")}, modules)
            body.write_text('#include "Helper.h"\nint body(){return NotDeclared;}\n')
            log.clear()
            with self.assertRaises(FileDiagnostic):
                build_plan(plan, None, None, log.append, parent)
            self.assertFalse(any("building cold" in line or "fallback" in line for line in log), log)
            self.assertTrue(any("file clone diagnostic" in line for line in log), log)

    def test_reject_ambiguous_or_incompatible_plans(self):
        for config, extra in [([], {}), (["Missing"], {}), (["A", "A"], {}), (["A"], {"pch": "Base"}),
                              (["A"], {"header_module_map": None}), (["A"], {"arguments": ["-include", "x.h"]})]:
            with self.subTest(config=config, extra=extra):
                node = dict(id="A", header_module_map="module.modulemap")
                node.update(extra)
                plan = dict(version=1, worker="w.exe", cache="cache", objects=[node],
                            win64_clone=dict(worker="c.exe", header="native.h", objects=config))
                with self.assertRaisesRegex(ValueError, "win64_clone"):
                    Build(Path.cwd() / "p.json", plan, None, print)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER") and os.getenv("UECLING_TEST_CLONE_WORKER"),
                         "Set the Win64 Worker and clone Worker paths")
    def test_share_native_parent_and_invalidate_at_the_right_level(self):
        with tempfile.TemporaryDirectory() as tmp, FileClone() as parent:
            root = Path(tmp).resolve()
            script = root / "My scripts"
            script.mkdir()
            (script / "module.modulemap").write_text('module Core { header "Core.h" export * }\n')
            (script / "Core.h").write_text("#pragma once\nconstexpr int N = 11;\n")
            (script / "Policy.h").write_text("#pragma once\nconstexpr int Policy = 1;\n")
            (script / "native.h").write_text('#pragma once\n#include "Core.h"\n#include "Policy.h"\n')
            (script / "Types.h").write_text("#pragma once\nconstexpr int Count = 2;\n")
            (script / "Registration.cpp").write_text('#include "Types.h"\nint meta(){return Count+N;}\n')
            source = script / "A.cpp"
            source.write_text('#include "Types.h"\nint f(){return Count+Policy+N;}\n')
            nodes = [dict(id=n, source=n+".cpp", include_dirs=["."], header_module_map="module.modulemap",
                          arguments=["-std=c++20"])
                     for n in ("A", "Registration")]
            config = dict(worker=os.environ["UECLING_TEST_CLONE_WORKER"],
                          header="native.h", objects=["A", "Registration"])
            plan = root / "p.json"
            plan.write_text(json.dumps(dict(version=1, directory=str(script), cache=str(root / "cache"),
                                            worker=os.environ["UECLING_TEST_WORKER"], objects=nodes,
                                            win64_clone=config)))
            def run(expected):
                log = []
                objects = build_plan(plan, None, None, log.append, parent)["objects"]
                self.assertFalse(any("fallback" in line for line in log), log)
                events = re.findall(r"file clone (\w+)\.obj parent=(\d+) child=(\d+)", "\n".join(log))
                self.assertEqual([e[0] for e in events], expected, log)
                self.assertTrue(all(int(pid)==parent.process.pid and pid!=child for _, pid, child in events))
                return objects

            def replace_same_stamp(name, old, new):
                path = script / name
                before = path.stat()
                path.write_text(path.read_text().replace(old, new))
                os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))
                self.assertEqual(before.st_size, path.stat().st_size)

            first = run(["A", "Registration"])
            original = parent.process
            self.assertEqual(first, run([]))
            # Clang 22 used to crash in CleanUpTU on a using directive.
            saved = source.read_bytes()
            source.write_text("namespace N {} using namespace N; int f(){return Missing + Other;}\n")
            failure = []
            with self.assertRaises(FileDiagnostic):
                build_plan(plan, None, None, failure.append, parent)
            self.assertFalse(any("fallback" in line for line in failure))
            self.assertTrue(any("file clone diagnostic" in line for line in failure))
            self.assertIs(parent.process, original)
            source.write_bytes(saved)
            self.assertEqual(first, run([]))
            replace_same_stamp("A.cpp", "Count+Policy", "Count-Policy")
            edit = run(["A"])
            self.assertEqual(first["Registration"], edit["Registration"])
            replace_same_stamp("Types.h", "= 2", "= 3")
            shape = run(["A", "Registration"])
            self.assertNotEqual(edit["Registration"], shape["Registration"])
            self.assertIs(parent.process, original)
            replace_same_stamp("Policy.h", "= 1", "= 2")
            run(["A", "Registration"])
            self.assertIsNot(parent.process, original)
            self.assertIsNotNone(original.poll())
            second = parent.process
            replace_same_stamp("Core.h", "= 11", "= 12")
            run(["A", "Registration"])
            self.assertIsNot(parent.process, second)
            prior = parent.process
            (parent.session / "stop").touch()
            prior.wait(timeout=10)
            replace_same_stamp("A.cpp", "Count-Policy", "Count+Policy")
            run(["A"])
            self.assertIsNot(parent.process, prior)
