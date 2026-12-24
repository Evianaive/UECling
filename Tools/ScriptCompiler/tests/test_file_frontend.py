"""The managed file compiler must preserve the user's actual translation unit."""
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch
import json
import os
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import locked_cache, read_dependencies
from BuildTypedScripts import collect_diagnostics
from FileClone import FileClone, FileDiagnostic
from TypedBuildService import EditorBuild


class FileFrontendTests(unittest.TestCase):
    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER") and os.getenv("UECLING_TEST_TRACE_WORKER"),
                         "Set the Win64 Worker and a trace-capable clone Worker")
    def test_typed_compile_observes_actual_imports_failed_queries_and_shadowing(self):
        with tempfile.TemporaryDirectory() as tmp, FileClone() as parent:
            root = Path(tmp).resolve()
            src = root / "Scripts"
            first, last = src / "First", src / "Last"
            first.mkdir(parents=True)
            last.mkdir()
            (src / "Empty.h").write_text("#pragma once\n")
            (src / "Core.h").write_text("#pragma once\nconstexpr int N = 1;\n")
            (src / "module.modulemap").write_text('module Core { header "Core.h" export * }\n')
            (last / "Choice.h").write_text("#define VALUE 2\n")
            node = dict(id="Ship", source="Ship.cpp", include_dirs=[".", "First", "Last"],
                        arguments=["-std=c++20"], header_module_map="module.modulemap")
            source = src / node["source"]
            program = ('#include "Core.h"\n#define NAME "Choice.h"\n#include NAME\n'
                       '#if __has_include("Optional.h")\n#include "Optional.h"\n#endif\n'
                       '#if 0\n#include "Never.h"\n#endif\nint Read(){return N + VALUE;}\n')

            def run(index, text):
                source.write_text(text)
                job = root / str(index)
                job.mkdir()
                profile = dict(version=1, worker=os.environ["UECLING_TEST_WORKER"], directory=str(src),
                               cache=str(root / "Cache"), objects=[node])
                if index:
                    profile["win64_clone"] = dict(worker=os.environ["UECLING_TEST_TRACE_WORKER"],
                                                  header="Empty.h", objects=["Ship"])
                build = EditorBuild(root / "plan.json", profile, job)
                build.environment["UECLING_TRACE_INCLUDES"] = "1"
                build.typed_clones = build.versioned_images = True
                build.file_parent = parent
                with locked_cache(build.cache):
                    obj = build.objects([node], {})["Ship"]
                if index == 2:
                    # A new search hit invalidates this fixture's PCM. Only
                    # the ordinary Worker may write the cold generation.
                    self.assertTrue(any("building cold modules" in e for e in build.events))
                    self.assertFalse(obj.with_name("compile-includes.json").exists())
                elif index:
                    report = json.loads(obj.with_name("compile-includes.json").read_bytes())
                    self.assertTrue(report["success"])
                    self.assertFalse(report["truncated"])
                    return report

            run(0, program)
            initial = run(1, program + "// first\n")
            items = {e["name"]: e for e in initial["includes"]}
            self.assertTrue(items["Core.h"]["imported"])
            self.assertEqual(items["Core.h"]["module"], "Core")
            self.assertEqual(Path(items["Core.h"]["pcm"]).suffix, ".pcm")
            self.assertEqual(Path(items["Choice.h"]["from"]), source)
            self.assertEqual(items["Choice.h"]["line"], 3)
            self.assertEqual(Path(items["Choice.h"]["file"]), last / "Choice.h")
            self.assertIn(first / "Choice.h", [Path(e["path"]) for e in initial["misses"]])
            self.assertEqual(items["Optional.h"]["kind"], "has_include")
            self.assertFalse(items["Optional.h"]["file"])
            self.assertNotIn("Never.h", items)
            (first / "Choice.h").write_text("#define VALUE 3\n")
            (first / "Optional.h").write_text("#pragma once\n")
            run(2, program + "// rebuild\n")
            second = run(3, program + "// next\n")
            items = {e["name"]: e for e in second["includes"]}
            self.assertEqual(Path(items["Choice.h"]["file"]), first / "Choice.h")
            self.assertEqual(Path(items["Optional.h"]["file"]), first / "Optional.h")
            with self.assertRaises(FileDiagnostic):
                run(4, program + '#include "Missing.h"\n')
            error, = (root / "Cache" / "obj-Ship").glob("*/clone.log")
            failed = json.loads(error.with_name("compile-includes.json").read_bytes())
            self.assertFalse(failed["success"])
            self.assertTrue(any(e["name"] == "Missing.h" and not e["file"] for e in failed["includes"]))
            self.assertFalse(error.with_name("Ship.obj").exists())

    def test_multiline_failure_keeps_the_message_location_and_following_note(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            log = root / "clone.log"
            log.write_text(
                "D:/Scripts/SomeType.h:91:15: error: static assertion failed due to requirement '[]() {\n"
                "  return false;\n}()': 脚本字段类型不兼容\n"
                "D:/Scripts/Other.h:19:4: note: requested here\n"
                "error: no source location\n", encoding="utf-8")
            ordinary = root / "worker.log"
            ordinary.write_text("other.cpp:7:2: error: name missing\n  Bad();\n  ^~~\n")
            result = {"diagnostics": []}
            collect_diagnostics(SimpleNamespace(logs=[("compile", log), ("compile", ordinary)]), result)
            failure, note, general, source = result["diagnostics"]
            self.assertEqual((failure["line"], failure["column"]), (91, 15))
            self.assertTrue(failure["message"].endswith("脚本字段类型不兼容"))
            self.assertNotIn("\n", failure["message"])
            self.assertEqual((note["severity"], note["line"]), ("note", 19))
            self.assertEqual(general["message"], "no source location")
            self.assertEqual(source["message"], "name missing")

    def test_old_binary_cannot_silently_select_the_interpreter_for_a_typed_file(self):
        with tempfile.TemporaryDirectory() as tmp, FileClone() as parent:
            root = Path(tmp)
            worker, header = root / "Worker.exe", root / "File.h"
            plan = SimpleNamespace(directory=root, cache=root, environment={}, global_inputs=(), typed_clones=True,
                                   snapshot=lambda paths: {str(f): "binary1" for f in paths})
            flags = ["-fno-implicit-modules", "-fmodule-file=Core=Core.pcm"]
            with patch("FileClone.subprocess.Popen") as launch:
                launch.return_value.poll.return_value = launch.return_value.returncode = 64
                for _ in range(2):
                    with self.assertRaises(ValueError):
                        parent.prepare(plan, worker, header, flags, {}, lambda *args: None, None)
                launch.assert_called_once()
                self.assertIn("--main-file-v1", launch.call_args.args[0])
                plan.snapshot = lambda paths: {str(f): "binary2" for f in paths}
                with self.assertRaises(ValueError):
                    parent.prepare(plan, worker, header, flags, {}, lambda *args: None, None)
                self.assertEqual(launch.call_count, 2)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER") and os.getenv("UECLING_TEST_CLONE_WORKER"),
                         "Set the Win64 Worker pair")
    def test_the_real_cpp_is_the_main_file_and_a_bad_statement_never_becomes_a_cell(self):
        with tempfile.TemporaryDirectory() as tmp, FileClone() as parent:
            root = Path(tmp).resolve()
            src = root / "Script files"
            src.mkdir()
            (src / "Empty.h").write_text("#pragma once\n")
            (src / "Core.h").write_text("#pragma once\nconstexpr int N = 19;\n")
            (src / "module.modulemap").write_text('module Core { header "Core.h" export * }\n')
            (src / "Gate.h").write_text(
                '#pragma once\n#define JOIN(x,y) x##y\n'
                'constexpr auto BaseFromHeader = __BASE_FILE__;\n'
                'constexpr int Level = JOIN(__INCLUDE_, LEVEL__);\n'
                '#if __INCLUDE_LEVEL__ != 1\n#error wrong include level\n#endif\n')
            node = dict(id="registration", source="Named.generated.cpp", include_dirs=["."],
                        arguments=["-std=c++20"], header_module_map="module.modulemap")
            source = src / node["source"]
            program = (
                '#include "Core.h"\n#include "Gate.h"\n'
                'static_assert(__INCLUDE_LEVEL__ == 0 && Level == 1);\n'
                'extern "C" __declspec(dllexport) int Read(){return N + __LINE__;}\n'
                'extern "C" __declspec(dllexport) const char* Base(){return BaseFromHeader;}\n')
            source.write_text(program)
            profile = dict(version=1, worker=os.environ["UECLING_TEST_WORKER"], directory=str(src),
                           cache=str(root / "Cache"), objects=[node])
            job_number = 0

            def run(clone):
                nonlocal job_number
                job = root / str(job_number)
                job_number += 1
                job.mkdir()
                plan = profile.copy()
                if clone:
                    plan["win64_clone"] = dict(worker=os.environ["UECLING_TEST_CLONE_WORKER"],
                                               header="Empty.h", objects=[node["id"]])
                build = EditorBuild(root / "plan.json", plan, job)
                build.typed_clones = build.versioned_images = True
                build.file_parent = parent
                with locked_cache(build.cache):
                    outputs = build.objects([node], {})
                    image = build.link(dict(id="Check", objects=[node["id"]], arguments=["/NOENTRY"]), outputs)
                self.assertEqual(any("file clone registration.obj parent=" in e for e in build.events), clone)
                code = ("import ctypes, json, sys; d=ctypes.WinDLL(sys.argv[1]);"
                        "d.Base.restype=ctypes.c_char_p;print(json.dumps([d.Read(),d.Base().decode()]))")
                return json.loads(subprocess.check_output([sys.executable, "-I", "-B", "-c", code, str(image["dll"])],
                                                          creationflags=subprocess.CREATE_NO_WINDOW, timeout=30))

            expected = run(False)
            self.assertEqual(expected, [23, source.as_posix()])
            self.assertEqual(run(True), expected)
            identity = parent.process
            source.write_text(program + "Read();\n")
            with self.assertRaises(FileDiagnostic):
                run(True)
            logs = list((root / "Cache" / "obj-registration").glob("*/clone.log"))
            self.assertEqual(len(logs), 1)
            self.assertIn("Named.generated.cpp:6:", logs[0].read_text(encoding="utf-8"))
            self.assertIn(source, read_dependencies(logs[0].with_name("clone-error.d"), src))
            self.assertFalse(logs[0].with_name("clone.d").exists())
            self.assertFalse(logs[0].with_name("clone.obj").exists())
            source.write_text(program.replace("N + __LINE__", "N - __LINE__"))
            self.assertEqual(run(True), [15, expected[1]])
            self.assertIs(parent.process, identity)
