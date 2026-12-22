"""Managed file builds overlap only independent read-only Clang children."""
from pathlib import Path
from types import SimpleNamespace
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import locked_cache
from FileClone import FileClone, FileClonePool, FileDiagnostic, registration_inventory
from TypedBuildService import EditorBuild, file_parents


class ParallelFileTests(unittest.TestCase):
    def test_limits_and_disabling(self):
        with patch("os.cpu_count", return_value=12), patch.dict(os.environ, UECLING_SERIAL_BUILD="0",
                                                               UECLING_PARALLEL_CLONES="on"):
            with file_parents() as pool:
                self.assertEqual(len(pool.slots), 3)
            for key, value in (("UECLING_SERIAL_BUILD", "1"), ("UECLING_PARALLEL_CLONES", "off")):
                with patch.dict(os.environ, {key: value}):
                    self.assertIsInstance(file_parents(), FileClone)
            with patch("os.cpu_count", return_value=4):
                self.assertIsInstance(file_parents(), FileClone)
        for invalid in (0, 4):
            self.assertRaises(ValueError, FileClonePool, invalid)

    def exercise(self, flags, fail=None, *, joined=False, hits=("B",)):
        build = SimpleNamespace(cache=Path("cache"), directory=Path("src"))
        events = []
        active = set()
        names = list("ABCDEFGH")
        nodes = [dict(id=k) for k in names]

        def send(slot, ctx, worker, header, args, inventory, src, *unused, on_dispatched=None):
            src = src.stem
            self.assertNotIn(slot, active)
            active.add(slot)
            events.append(("send", src, len(active)))
            try:
                if on_dispatched:
                    on_dispatched()
                if fail == src:
                    raise FileDiagnostic(src)
                return src + ".obj"
            finally:
                active.remove(slot)
                events.append(("receive", src, len(active)))

        with FileClonePool(3) as pool, patch.object(FileClone, "compile", send):
            def compile_one(node):
                if node["id"] in hits:
                    return node["id"] + ".obj"  # existing object
                return pool.compile(build, None, None, flags, {}, Path(node["id"] + ".cpp"),
                                    Path(node["id"] + ".obj"), None, None, None)

            reg = dict(id="registration") if joined else None
            if fail:
                with self.assertRaisesRegex(FileDiagnostic, fail):
                    pool.objects(nodes, compile_one, registration=reg)
                self.assertEqual([v[1] for v in events if v[0] == "receive"],
                                 ["D", "C", "A", "registration"] if joined else ["D", "C", "A"])
                self.assertFalse(active)
                self.assertCountEqual(pool.available, pool.slots)
                self.assertFalse(pool.joined)
                fail = None
            results = pool.objects(nodes, compile_one, registration=reg)
            if joined:
                names.append("registration")
            self.assertEqual(list(results), names)
            self.assertEqual(list(results.values()), [k + ".obj" for k in names])
            self.assertFalse(active)
        return max(n for _, _, n in events)

    def test_writer_is_serialized_and_siblings_are_drained(self):
        for flags in ([], ["-fno-implicit-modules"], ["-fmodule-file=Core=Core.pcm"]):
            self.assertEqual(self.exercise(flags), 1)
        self.assertEqual(self.exercise(["-fmodule-file=Core=Core.pcm", "-fno-implicit-modules"], "C"), 3)
        self.assertEqual(self.exercise(["-fmodule-file=Core=Core.pcm", "-fno-implicit-modules"], "C",
                                       joined=True), 4)  # B reuses its OBJ. D fills the third ordinary slot.

    def test_cached_predecessors_do_not_delay_a_late_miss(self):
        flags = ["-fmodule-file=Core=Core.pcm", "-fno-implicit-modules"]
        # The Actor project edits file six and generates new registration.
        # Five cache hits must not force registration to wait before it.
        self.assertEqual(self.exercise(flags, joined=True, hits="ABCDEGH"), 2)
        self.assertEqual(self.exercise(flags, joined=True, hits="ABCDEFGH"), 1)
        self.assertEqual(self.exercise(flags, hits="BCDEFG"), 2)
        self.assertEqual(self.exercise(flags, joined=True, hits=()), 4)
        self.assertEqual(self.exercise([], joined=True, hits="ABCDEGH"), 1)

    def test_only_the_parent_can_omit_an_isolated_generated_directory(self):
        with tempfile.TemporaryDirectory() as tmp:
            build = SimpleNamespace(cache=Path(tmp).resolve())
            parent_hints = []
            for digit in "ab":
                folder = build.cache / "generate-registration" / (digit * 32) / "registration"
                folder.mkdir(parents=True)
                source = folder / "SomeType.generated.cpp"
                source.write_text(f"// {digit}\n")
                build.registration_directory = folder
                full = {str(folder): "names", "other": "unchanged"}
                hint = registration_inventory(build, source, [], full)
                self.assertIn(str(folder), full)
                self.assertNotIn(str(folder), hint)
                parent_hints.append(hint)
                self.assertIs(registration_inventory(build, source, ["-I" + folder.as_posix()], full), full)
                (folder / "other.h").touch()
                self.assertIs(registration_inventory(build, source, [], full), full)
            self.assertEqual(*parent_hints)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER") and os.getenv("UECLING_TEST_CLONE_WORKER"),
                         "Set the Win64 Worker pair")
    def test_cold_pcm_multiple_batches_error_recovery_and_real_dll(self):
        self.exercise_native(False)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER") and os.getenv("UECLING_TEST_CLONE_WORKER"),
                         "Set the Win64 Worker pair")
    def test_joined_registration_has_its_own_slot_and_recovers_from_an_error(self):
        self.exercise_native(True)

    def exercise_native(self, joined):
        with tempfile.TemporaryDirectory() as tmp, FileClonePool(3) as pool:
            root = Path(tmp).resolve()
            src = root / "Script files"
            src.mkdir()
            (src / "Empty.h").write_text("#pragma once\n")
            (src / "Core.h").write_text("#pragma once\nconstexpr int N = 10;\n")
            (src / "Extra.h").write_text('#pragma once\n#include "Core.h"\nconstexpr int K = 13;\n')
            (src / "module.modulemap").write_text('module Core { header "Core.h" export * }\n'
                                                 'module Extra { header "Extra.h" export * }\n')
            names = [*"ABCDEFG", "registration"]
            nodes = [dict(id=n, source=n + ".cpp", include_dirs=["."], arguments=["-std=c++20"],
                          header_module_map="module.modulemap") for n in names]
            profile = dict(version=1, worker=os.environ["UECLING_TEST_WORKER"], directory=str(src),
                           cache=str(root / "Cache"), objects=nodes, win64_clone=dict(
                               worker=os.environ["UECLING_TEST_CLONE_WORKER"], header="Empty.h",
                               objects=names if joined else names[:-1]))
            values = {}
            ncore = 10

            def edit(name, add, *, extra=False, bad=False):
                includes = '#include "Core.h"\n' + ('#include "Extra.h"\n' if extra else '')
                formula = "MissingName" if bad else f"N + {add}" + (" + K" if extra else "")
                (src / (name + ".cpp")).write_text(
                    includes + f'extern "C" __declspec(dllexport) int Read{name}(){{return {formula};}}\n')
                values[name] = add + (13 if extra else 0)

            runs = []

            def run():
                job = root / str(len(runs))
                job.mkdir()
                b = EditorBuild(root / "plan.json", profile, job)
                runs.append(b)
                b.typed_clones = b.overlap_registration = b.versioned_images = True
                b.clone_registration = joined
                b.file_parent = pool
                b.scan_jobs = 4
                with locked_cache(b.cache):
                    outputs = b.objects(nodes, {})
                    self.assertEqual(list(outputs), names)
                    image = b.link(dict(id="Checks", objects=names, arguments=["/NOENTRY"]), outputs)
                code = ("import sys,ctypes,json;dll=ctypes.WinDLL(sys.argv[1]);"
                        "print(json.dumps([getattr(dll,'Read'+n)() for n in sys.argv[2:]]))")
                actual = json.loads(subprocess.check_output([sys.executable, "-I", "-B", "-c", code,
                                                              str(image["dll"]), *names],
                                                             creationflags=subprocess.CREATE_NO_WINDOW, timeout=30))
                self.assertEqual(actual, [ncore + values[n] for n in names])
                return outputs

            for i, name in enumerate(names):
                edit(name, i)
            cold = run()
            for i, name in enumerate(names):
                edit(name, i + 20)
            hot = run()
            self.assertTrue(all(cold[n] != hot[n] for n in names))
            events = "\n".join(runs[-1].events)
            clone = re.findall(r"file clone (\w+)\.obj parent=(\d+) child=(\d+)", events)
            self.assertCountEqual([x[0] for x in clone], names if joined else names[:-1])
            self.assertEqual(len(set(x[1] for x in clone)), 4 if joined else 3)
            self.assertFalse(any(v[1] == v[2] for v in clone))
            self.assertEqual("registration overlap" in events, not joined)
            self.assertEqual(hot, run())
            edit("A", 40)
            edit("C", 42, bad=True)
            with self.assertRaises(FileDiagnostic):
                run()
            self.assertCountEqual(pool.available, pool.slots)
            self.assertFalse(any("fallback" in v for v in runs[-1].events))
            edit("C", 42)
            recovered = run()
            self.assertEqual([n for n in names if hot[n] != recovered[n]], ["A", "C"])
            if joined:
                identity = pool.registration.process
                edit("registration", 44, bad=True)
                edit("B", 45)
                with self.assertRaises(FileDiagnostic):
                    run()
                self.assertCountEqual(pool.available, pool.slots)
                self.assertFalse(pool.joined)
                edit("registration", 44)
                run()
                self.assertIs(pool.registration.process, identity)
            # A previously unused PCM requires a writer. A sibling already
            # running against the old set must finish without losing inputs.
            edit("A", 50)
            edit("B", 51, extra=True)
            run()
            self.assertTrue(any("building cold module Extra" in v for v in runs[-1].events))
            edit("C", 62)
            pool.slots[0].close()
            run()
            old = (src / "Core.h").stat()
            ncore = 30
            (src / "Core.h").write_text("#pragma once\nconstexpr int N = 30;\n")
            os.utime(src / "Core.h", ns=(old.st_atime_ns, old.st_mtime_ns))
            run()
