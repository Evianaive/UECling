"""Regression checks for interprocess results, IDE flags and batched reflection."""
from contextlib import nullcontext
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
from BuildIncremental import write_json
from BuildTypedScripts import TypedBuild, compile_database, replace_json
from GenerateTypedReflection import generated_header
from ResolveUeModules import export_digest, target_index
from TypedBuildService import EditorBuild, RetryDiscovery, ensure_profile, run_job
from TypedReflectionDiscovery import header_preview


def sharing_error(code):
    error = PermissionError("test")
    error.winerror = code
    return error


class EditorWorkflow(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.header = self.root / "Types.h"
        self.header.write_text('#include "Types.generated.h"\n' + "".join(
            f"UCLASS()\nclass U{name} : public UObject\n{{\n GENERATED_BODY()\npublic:\n"
            " UPROPERTY(EditAnywhere)\n int32 Value = 7;\n"
            " UFUNCTION(BlueprintCallable)\n int32 Compute(int32 Delta) const;\n};\n"
            for name in ("Counter", "Limiter")), encoding="utf-8")
        self.source = self.root / "Types.cpp"
        self.source.write_text('#include "Types.h"\n')

    def test_module_progress_counts_files_once_and_preserves_failure_stage(self):
        plan = dict(version=1, cache="cache", worker="w.exe")
        build = EditorBuild(self.root / "plan.json", plan, self.root)
        inputs = {}
        with patch.object(TypedBuild, "header_modules", side_effect=lambda *args: nullcontext(inputs)):
            build.stage = "generate"
            with build.header_modules(None, {}, []):
                self.assertEqual(build.stage, "generate")
                inputs.update({"Core.pcm": "digest", "Core.h": "header"})
            build.stage = "compile"
            inputs["Other.pcm"] = "digest"
            for _ in range(2):
                with build.header_modules(None, {}, []):
                    pass
            self.assertEqual(build.new_pcms, {"Core.pcm"})
            self.assertEqual(build.cached_pcms, {"Other.pcm"})
            self.assertEqual([t["stage"] for t in build.times], ["profile", "generate", "compile"])
            self.assertEqual([json.loads(p.read_text())["stage"] for p in sorted(self.root.glob("stage-*.json"))],
                             ["profile", "generate", "pcm", "generate", "compile"])
            inputs.clear()
            with self.assertRaisesRegex(ValueError, "bad header"), build.header_modules(None, {}, []):
                raise ValueError("bad header")
            self.assertEqual(build.stage, "compile")

    def test_moving_reflection_lines_changes_contents_not_native_search(self):
        plan = dict(version=1, cache="cache", worker="w.exe")
        declaration = dict(module="Scripts")

        def preview():
            build = TypedBuild(self.root / "plan.json", plan)
            path = build.preview(declaration, self.header)
            return build, path, build.inventory(path.parent)

        first, include, names = preview()
        snapshot = first.snapshot([include])
        self.header.write_text("\n" + self.header.read_text(encoding="utf-8"), encoding="utf-8")
        second, moved, after = preview()
        self.assertEqual((include, names), (moved, after))
        self.assertFalse(second.unchanged(snapshot))
        self.assertEqual(moved.read_text(encoding="utf-8"), generated_header(header_preview(self.header), "Scripts"))
        (moved.parent / "Shadow.h").touch()
        with self.assertRaisesRegex(ValueError, "Unexpected file"):
            preview()

    def test_win32_transient_reader_retry_is_bounded(self):
        for publish in (write_json, replace_json):
            with self.subTest(publish=publish.__name__):
                out = self.root / "status.json"
                out.write_text("old")
                original = Path.replace
                calls = []

                def replace(path, target):
                    calls.append(path)
                    if len(calls) <= 2:
                        self.assertEqual(target.read_text(), "old")
                        raise sharing_error(31 + len(calls))
                    return original(path, target)

                with patch.object(Path, "replace", replace), patch("BuildIncremental.time.sleep"):
                    publish(out, {} if publish is write_json else "{}")
                self.assertEqual(len(calls), 3)
                self.assertEqual(json.loads(out.read_text()), {})
                for code, count in [(5, 1), (32, 6)]:
                    with patch.object(Path, "replace", side_effect=sharing_error(code)) as move, \
                            patch("BuildIncremental.time.sleep"), self.assertRaises(PermissionError):
                        publish(out, {} if publish is write_json else "{}")
                    self.assertEqual(move.call_count, count)

    def test_existing_project_profile_is_not_replaced(self):
        path = self.root / "Config/UEClingTypedScripts.json"
        path.parent.mkdir()
        path.write_text('{"custom":true}')
        self.assertEqual(ensure_profile(self.root / "Demo.uproject", self.root / "Saved", True), path)
        self.assertEqual(path.read_text(), '{"custom":true}')

    def test_progress_never_overwrites_a_reader_and_does_not_authorize_results(self):
        plan = dict(version=1, cache="cache", worker="w.exe")
        build = EditorBuild(self.root / "plan.json", plan, self.root)
        first = self.root / "stage-0.json"
        with first.open("rb") as held:
            build.stage = "pch"
            with patch("TypedBuildService.write_json", side_effect=sharing_error(5)):
                build.stage = "modules"
            self.assertEqual(build.stage, "modules")
            build.stage = "compile"
            self.assertEqual(json.load(held)["stage"], "profile")
        stages = [json.loads((self.root / f"stage-{n}.json").read_text())["stage"] for n in range(3)]
        self.assertEqual(stages, ["profile", "pch", "compile"])
        self.assertEqual([p["stage"] for p in build.times], ["profile", "pch", "modules", "compile"])
        self.assertEqual([p["stage"] for p in build.progress.markers], ["profile", "pch", "modules", "compile"])
        self.assertIn("Progress unavailable", build.events[-1])
        self.assertFalse((self.root / "result.ready").exists())

    def test_retries_share_one_job_timeline_and_keep_first_attempt(self):
        job = "test-retry"
        directory = self.root / job
        directory.mkdir()
        profile = self.root / "external" / "plan.json"
        profile.parent.mkdir()
        profile.write_text(json.dumps(dict(version=1, cache="cache", worker="w.exe")))
        attempts = []

        def compile_candidate(build, *args, **kwargs):
            attempts.append(build)
            build.stage = "compile"
            if len(attempts) == 1:
                build.publish_progress("pcm")
                raise RetryDiscovery("discovery changed")
            raise ValueError("second attempt failed")

        with patch("TypedBuildService.ensure_profile", return_value=profile), \
                patch("TypedBuildService.build_candidate", side_effect=compile_candidate):
            result = run_job(self.root, self.root, job, None, False)
        self.assertFalse(result["ok"])
        self.assertEqual(result["stage"], "compile")
        markers = result["progress"]
        self.assertEqual([m["stage"] for m in markers],
                         ["prepare profile", "profile", "compile", "pcm", "retry", "profile", "compile"])
        self.assertEqual([json.loads((directory / f"stage-{i}.json").read_text()) for i in range(len(markers))],
                         markers)
        offsets = [m["ms"] for m in markers] + [result["elapsed_ms"]]
        self.assertEqual(offsets, sorted(offsets))
        self.assertEqual([m["stage"] for m in result["timings"]], ["profile", "compile"])

    def test_export_snapshot_keeps_selection_and_detects_same_stamp_replacement(self):
        from hashlib import sha256
        ubt = self.root / "Modules.json"
        uht = self.root / "Editor.uhtmanifest"
        ubt.write_bytes(b"before")
        uht.write_bytes(b"manifest")
        config = dict(ubt=str(ubt), uht=str(uht))
        expected = {str(p): sha256(p.read_bytes()).hexdigest() for p in (ubt, uht)}
        plan = dict(version=1, cache="cache", worker="w.exe", target_inputs=expected)
        build = TypedBuild(self.root / "profile.json", plan)
        stamp = ubt.stat()
        export_digest.cache_clear()
        build.check_target(plan, config)
        self.assertFalse(build.inputs_changed(expected))
        self.assertEqual(export_digest(b"before"), expected[str(ubt)])
        self.assertEqual(export_digest.cache_info().hits, 1)
        ubt.write_bytes(b"change")
        os.utime(ubt, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        with patch("ResolveUeModules.load_index") as select:
            target_index(build, config)
            select.assert_called_once_with(b"before", b"manifest")
        self.assertTrue(build.inputs_changed(expected))
        with self.assertRaisesRegex(ValueError, "Target input changed"):
            TypedBuild(self.root / "profile.json", plan).check_target(plan, config)

    def test_header_uses_matching_consumer_environment(self):
        build = TypedBuild(self.root / "profile.json", dict(version=1, cache="cache", worker="w.exe"))
        nodes = [dict(id="Helper", source="Other.cpp", arguments=["-DHELPER=1"]),
                 dict(id="Types", source="Types.cpp", include_dirs=["Generated"],
                      arguments=["-DTEST=2", "-gmodules", "-MD", "-MF", "out.d"])]
        commands, omitted = compile_database(build, nodes, [], header=self.header, owner="Types")
        self.assertEqual(len(commands), 3)
        self.assertEqual(omitted, [])
        self.assertEqual(commands[-1]["file"], self.header.as_posix())
        flags = commands[-1]["arguments"]
        self.assertIn("-fsyntax-only", flags)
        self.assertIn("-DTEST=2", flags)
        self.assertIn((self.root / "Generated").as_posix(), flags)
        self.assertTrue(set(flags).isdisjoint(["-DHELPER=1", "-MD", "-MF", "-gmodules", "out.d"]))
        self.assertEqual(flags[:-2], commands[-2]["arguments"][:-2])

    def test_preview_only_predicts_unambiguous_method_names(self):
        scans = header_preview(self.header)
        self.assertEqual([s["class_name"] for s in scans], ["UCounter", "ULimiter"])
        self.assertEqual(generated_header(scans, "Scripts").count("DECLARE_FUNCTION(execCompute)"), 2)
        self.header.write_text(self.header.read_text().replace("int32 Compute", "virtual int32 Compute"))
        self.assertIsNone(header_preview(self.header))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set the real Win64 Worker path")
    def test_two_records_share_one_ast_and_match_per_class_output(self):
        # Only external declarations needed for discovery. Clang still parses
        # the field initializers, types, markers and author-written methods.
        includes = self.root / "UObject"
        includes.mkdir()
        (self.root / "CoreTypes.h").write_text(
            "#pragma once\nusing TCHAR = wchar_t;\nusing ANSICHAR = char;\n#define TEXT(Literal) L##Literal\n")
        (includes / "ScriptMacros.h").touch()
        (includes / "ObjectMacros.h").write_text(
            'static_assert(sizeof(SCRIPT_PATH) == sizeof("C:/Sample Dir/Head"));\n'
            "using int32 = int;\nstruct UObject { using ThisClass = UObject; };\n"
            "struct UClass;\nenum class ETypeConstructPhase;\n"
            "#define UCLASS(...)\n#define GENERATED_BODY(...)\n#define UPROPERTY(...)\n#define UFUNCTION(...)\n"
            "namespace std { template<class T, class U> inline constexpr bool is_base_of_v = __is_base_of(T, U);\n"
            "template<class T, class U> inline constexpr bool is_same_v = __is_same(T, U); }\n")
        flags = self.root / "flags.json"
        # TypedAst uses Windows tokenization, --compile-only uses driver
        # escaping. Backslashes must survive exactly once in both paths.
        flags.write_text(json.dumps(["-std=c++20", "-I", self.root.as_posix(),
                                     r'-DSCRIPT_PATH="C:\\Sample Dir\\Head"']))
        for mode in ("old", "batch"):
            out = self.root / mode
            args = [sys.executable, str(TOOLS / "GenerateTypedReflection.py"),
                    "--worker", os.environ["UECLING_TEST_WORKER"], "--arguments", str(flags),
                    "--header", str(self.header), "--module", "Scripts", "--managed-load",
                    "--output", str(out), "--metadata-output", str(out / "metadata.json")]
            if mode == "batch":
                args.append("--typed-ast")
            result = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
        for name in ("Types.generated.h", "Types.generated.cpp", "metadata.json"):
            self.assertEqual((self.root / "old" / name).read_bytes(), (self.root / "batch" / name).read_bytes())
        self.assertEqual((self.root / "batch/Types.generated.h").read_text(encoding="utf-8"),
                         generated_header(header_preview(self.header), "Scripts"))
