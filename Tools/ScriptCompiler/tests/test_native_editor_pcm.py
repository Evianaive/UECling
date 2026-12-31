"""Win64 Editor PCM acquisition must work without script sources or a writable consumer."""
from concurrent.futures import ThreadPoolExecutor
import json
from threading import Barrier
import os
from pathlib import Path
from types import SimpleNamespace
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from BuildIncremental import digest, locked_cache, notebook_context
from BuildTypedScripts import TypedBuild
import NativeEditorPCM as native


class NativeEditorTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.source = self.root / "EditorSurface.cpp"
        self.pcm = self.root / "UECore-123.pcm"
        self.lib = self.root / "UnrealEditor-Core.lib"
        self.lib.write_bytes(b"import")
        self.pcm.write_bytes(b"first")
        self.file = self.root / "context.json"
        self.file.write_text(json.dumps(dict(
            arguments=["-fmodules", "-fno-implicit-module-maps", "-fmodules-cache-path=private"],
            pcm=[str(self.pcm)])), encoding="utf8")
        self.build = SimpleNamespace(
            path=Path, file_contexts={"surface": self.file},
            snapshot=lambda files: {str(p): digest(p) for p in files})

    def context(self):
        return notebook_context(self.build, [dict(id="surface")], dict(libraries=[self.lib]))

    def test_typed_and_standalone_use_identical_readonly_contract(self):
        first = self.context()
        native.validate_environment(first, ["Core"])
        self.assertEqual(first["libraries"], [str(self.lib)])
        self.assertNotIn("-fmodules-cache-path=private", first["arguments"])
        self.assertIn("-fno-implicit-modules", first["arguments"])
        self.assertIn(f"-fmodule-file=UECore={self.pcm}", first["arguments"])
        self.pcm.write_bytes(b"other")
        self.assertNotEqual(first["identity"], self.context()["identity"])

    def test_incomplete_and_mixed_generations_fail_closed(self):
        for arg in ["-include-pch", "-fmodules-cache-path=other", "-fimplicit-modules",
                    "-fimplicit-module-maps", "-fmodule-file=UECore=unverified.pcm"]:
            with self.subTest(arg=arg), self.assertRaises(ValueError):
                env = self.context()
                env["arguments"].append(arg)
                native.validate_environment(env, ["Core"])
        env = self.context()
        with self.assertRaisesRegex(ValueError, "library"):
            native.validate_environment(env, ["Core", "Engine"])
        self.pcm.unlink()
        with self.assertRaisesRegex(ValueError, "missing native PCM"):
            native.validate_environment(env, ["Core"])

    def test_duplicate_modules_and_ambiguous_bindings_are_rejected(self):
        env = self.context()
        other = self.root / "UECore-other.pcm"
        other.write_bytes(b"another version")
        env["pcm"].append(str(other))
        env["arguments"].append(f"-fmodule-file=UECore={other}")
        with self.assertRaisesRegex(ValueError, "Duplicate"):
            native.validate_environment(env, ["Core"])
        env = self.context()
        env["arguments"].append(f"-fmodule-file=UECore={self.pcm}")
        with self.assertRaisesRegex(ValueError, "bindings"):
            native.validate_environment(env, ["Core"])

    def test_no_script_needed_and_local_shadows_rejected(self):
        owners, headers = {}, {}
        for owner, name in native.HEADERS:
            root = self.root / owner
            owners[owner] = {"Directory": root}
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"")
            headers[path] = dict(module=owner, include=name)
        index = SimpleNamespace(modules=owners, native_header=headers.get)
        node = dict(include_dirs=[m["Directory"] for m in owners.values()], system_include_dirs=[])
        self.assertEqual(len(native.editor_headers(index, node, self.source)), len(native.HEADERS))
        self.assertFalse((self.root / "Scripts").exists())
        (self.root / native.HEADERS[0][1]).write_bytes(b"")
        with self.assertRaisesRegex(ValueError, "shadowed"):
            native.editor_headers(index, node, self.source)

    def test_target_change_rejected_before_publication(self):
        plan = dict(win64_ue_modules=dict(ubt="ubt", uht="uht"),
                    target_inputs={str(self.lib): digest(self.lib)})
        native.verify_target(plan)
        self.lib.write_bytes(b"target changed")
        with self.assertRaisesRegex(ValueError, "target changed"):
            native.verify_target(plan)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Requires the Win64 Worker")
    def test_cold_editor_then_typed_reader_and_incompatible_define(self):
        include = self.root / "native"
        include.mkdir()
        header = include / "Core.h"
        header.write_text("#pragma once\nconstexpr int Answer = 42;\n")
        self.source.write_text('#include "Core.h"\nint read() { return Answer; }\n')
        common = self.root / "shared"
        plan = dict(version=1, worker=os.environ["UECLING_TEST_WORKER"], cache=str(common))
        editor = native.EditorSurfaceBuild(self.root / "editor.json", plan, None, lambda s: None)
        text = f'module UECore {{ header "{header.as_posix()}" export * }}\n'
        with locked_cache(editor.cache):
            mapping = editor.publish_generated_map(editor.cache, text)
            editor.native_module_sets[mapping] = ("UECore",)
            editor.compile(dict(id="surface", source=str(self.source), arguments=["-std=c++20"],
                                include_dirs=[str(include)], header_module_map=str(mapping)), None, "obj")
            first = json.loads(editor.file_contexts["surface"].read_bytes())["pcm"]
        self.assertEqual(len(first), 1)
        stamp = Path(first[0]).stat().st_mtime_ns

        def consume(extra):
            typed = TypedBuild(self.root / "typed.json", dict(plan, cache="private",
                               win64_editor_pcm_cache=str(common)))
            with locked_cache(typed.cache):
                self.assertEqual(mapping, typed.publish_generated_map(typed.cache, text))
                typed.publish_headers(dict(module="Sample"), [(self.root / "Types.h", "#pragma once\n")])
                typed.script_header_root = typed.generated_include
                typed.native_module_sets[mapping] = ("UECore",)
                typed.compile(dict(id="typed", source=str(self.source), arguments=["-std=c++20", *extra],
                                   include_dirs=[str(typed.generated_include), str(include)],
                                   header_module_map=str(mapping)), None, "obj")
                ctx = json.loads(typed.file_contexts["typed"].read_bytes())
                self.assertIn("-fno-implicit-modules", ctx["arguments"])
                return ctx["pcm"]

        self.assertEqual(first, consume([]))
        self.assertNotEqual(first, consume(["-DDIFFERENT_CONFIGURATION=1"]))
        self.assertEqual(Path(first[0]).stat().st_mtime_ns, stamp)
        self.assertFalse((self.root / "private" / "pcm").exists())

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Requires the Win64 Worker")
    def test_parallel_publication_preserves_previous_and_rechecks_content(self):
        include = self.root / "engine"
        include.mkdir()
        header = include / "Value.h"
        header.write_text("#pragma once\nconstexpr int Value = 19;\n")
        stamp = header.stat()
        self.source.write_text('#include "Value.h"\nint run() { return Value; }\n')
        text = f'module UEShared {{ header "{header.as_posix()}" export * }}\n'
        common = self.root / "native"
        barrier = Barrier(2, timeout=30)

        def produce(label, sync=False):
            plan = dict(version=1, worker=os.environ["UECLING_TEST_WORKER"], cache=label,
                        win64_editor_pcm_cache=str(common))
            build = native.EditorSurfaceBuild(self.root / "plan.json", plan, None, lambda _: None)
            with locked_cache(build.cache):
                if sync:
                    barrier.wait()
                mapping = build.publish_generated_map(build.cache, text)
                build.native_module_sets[mapping] = ("UEShared",)
                build.compile(dict(id="test", source=str(self.source), arguments=["-std=c++20"],
                                   include_dirs=[str(include)], header_module_map=str(mapping)), None, "obj")
                ctx = json.loads(build.file_contexts["test"].read_bytes())
                return ctx["pcm"], "-fno-implicit-modules" in ctx["arguments"]

        with ThreadPoolExecutor(2) as pool:
            a, b = list(pool.map(lambda n: produce(n, True), ["A", "B"]))
        self.assertEqual(a[0], b[0])
        self.assertNotEqual(a[1], b[1], "Only one producer may populate a shared generation")
        self.assertEqual(len(list((common / "pcm").rglob("*.pcm"))), 1)
        (index,) = (common / "pcm").glob("*/current.json")
        saved = index.read_bytes()
        original = Path(a[0][0])
        original_hash = digest(original)
        header.write_text("#error broken\n")
        with self.assertRaises((RuntimeError, ValueError)):
            produce("bad")
        self.assertEqual(saved, index.read_bytes())
        header.write_text("#pragma once\nconstexpr int Value = 91;\n")
        os.utime(header, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        self.assertEqual(stamp.st_size, header.stat().st_size)
        latest, readonly = produce("changed")
        self.assertFalse(readonly)
        self.assertNotEqual(latest, a[0])
        self.assertEqual(produce("reopen"), (latest, True))
        self.assertEqual(digest(original), original_hash)


if __name__ == "__main__":
    unittest.main()
