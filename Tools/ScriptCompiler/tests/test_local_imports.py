"""Keep the target of a local Win64 dllimport alive before handing an image to UE."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import Build, write_response


class LocalImports(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.worker = self.root / "stub.exe"
        self.worker.touch()
        (self.root / "clangCppInterOp.dll").touch()
        self.objects = {name: self.root / (name + ".obj") for name in ("caller", "definition")}
        for path in self.objects.values():
            path.touch()
        self.calls = []

    def build(self, options, run=None):
        plan = dict(version=1, worker=str(self.worker), cache="cache")
        build = Build(self.root / "plan.json", plan, None, lambda message: None)
        build.cache.mkdir(exist_ok=True)
        if run:
            build.run_worker = run
        return build.link(dict(id="Trial", objects=list(self.objects), arguments=options), self.objects)

    def simulate(self, mode, response, log):
        self.assertEqual(mode, "--link")
        self.calls.append(response.read_text(encoding="utf-8"))
        log.write_text("lld-link: warning: local import [LNK4217]\n")
        for suffix in (".dll", ".pdb"):
            (log.parent / ("Trial" + suffix)).write_bytes(str(len(self.calls)).encode())

    def test_retry_only_publishes_and_reuses_the_final_image(self):
        options = ["/opt:noref", "-OPT:REF,NOICF"]
        outputs = self.build(options, self.simulate)
        self.assertEqual(len(self.calls), 2)
        self.assertTrue(self.calls[-1].rstrip().endswith("/OPT:NOREF"))
        self.assertEqual(outputs["dll"].read_bytes(), b"2")
        self.assertEqual(outputs["pdb"].read_bytes(), b"2")
        self.assertEqual(self.build(options, self.simulate), outputs)
        self.assertEqual(len(self.calls), 2)

    def test_warning_suppression_cannot_skip_retention(self):
        self.build(["/opt:ref", "/IGNORE:4099,4217"], self.simulate)
        self.assertEqual(len(self.calls), 1)
        self.assertTrue(self.calls[0].rstrip().endswith("/OPT:NOREF"))
        self.build(["/opt:ref", "/opt:noicf,noref"], self.simulate)
        self.assertEqual(len(self.calls), 2)

    def test_failed_retry_keeps_previous_action(self):
        previous = self.build(["/OPT:NOREF"], self.simulate)
        index = previous["dll"].parent.parent / "current.json"
        saved = index.read_bytes()

        def broken(mode, response, log):
            if "noref" in response.name:
                raise ValueError("link failed")
            self.simulate(mode, response, log)

        with self.assertRaisesRegex(ValueError, "link failed"):
            self.build(["/OPT:REF"], broken)
        self.assertEqual(saved, index.read_bytes())
        self.assertEqual(previous["dll"].read_bytes(), b"1")

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER on Win64")
    def test_real_linker_keeps_function_and_data_without_loading_dll(self):
        self.worker = Path(os.environ["UECLING_TEST_WORKER"])
        text = {
            "caller": 'extern "C" __declspec(dllimport) int Add(int);\n'
                      'extern "C" __declspec(dllimport) int Data;\n'
                      'extern "C" __declspec(dllexport) int Check(int x) { return Add(x) + Data; }\n',
            "definition": 'extern "C" { __declspec(noinline) int Add(int x) { return x + 3; } int Data = 5; }\n',
        }
        for name, obj in self.objects.items():
            source, rsp = obj.with_suffix(".cpp"), obj.with_suffix(".rsp")
            source.write_text(text[name], encoding="utf-8")
            write_response(rsp, ["clang", "--no-default-config", "-nostdinc", "-std=c++20",
                                 "-fms-extensions", "-ffunction-sections", "-fdata-sections",
                                 "-c", "-o", obj.as_posix(), source.as_posix()])
            subprocess.run([self.worker, "--compile-only", rsp], check=True, cwd=self.root)
        link_map = self.root / "link.map"
        self.build(["/NOENTRY", "/OPT:REF", "/threads:1", "/MAP:" + link_map.as_posix()])
        symbols = link_map.read_text(encoding="utf-8", errors="replace")
        for name in ("Add", "Data"):
            self.assertRegex(symbols, r"\s__imp_" + name + r"\s+")
            self.assertRegex(symbols, r"\s" + name + r"\s+[a-fA-F0-9]+[^\n]*definition\.obj")
