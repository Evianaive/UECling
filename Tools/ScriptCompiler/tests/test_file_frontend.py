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
from BuildIncremental import locked_cache
from BuildTypedScripts import collect_diagnostics
from FileClone import FileClone, FileDiagnostic
from TypedBuildService import EditorBuild


class FileFrontendTests(unittest.TestCase):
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
            source.write_text(program.replace("N + __LINE__", "N - __LINE__"))
            self.assertEqual(run(True), [15, expected[1]])
            self.assertIs(parent.process, identity)
