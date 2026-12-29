"""Module discovery without requiring a UE installation."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import sys
import tempfile
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from AuditUeImports import probe
from BuildIncremental import Build, build_plan, digest, locked_cache
from GenerateHeaderModules import generate, parse_includes, textual_reason
from ResolveUeModules import (ModuleIndex, check_ufunction_layout, native_probe_headers, plain_prefix,
                              prepare_header_modules,
                              scan_args, scan_identity, unresolved_names)


class ExplicitSearchTests(unittest.TestCase):
    def test_unstructured_file_options_do_not_borrow_an_inventory(self):
        from ResolveUeModules import has_untracked_search
        managed = ["-std=c++20", "-Wno-unused-value", "-Xclang", "-fincremental-extensions",
                   "-fms-runtime-lib=dll", "-fpack-struct=8", "-D", "CORE_API=__declspec(dllimport)",
                   "-resource-dir", str(Path(__file__).resolve().parent)]
        self.assertFalse(has_untracked_search(dict(arguments=managed)))
        for extra in (["-I", "more"], ["--include-directory=more"], ["--include-directory-after", "more"],
                      ["--include-prefix=other", "--include-with-prefix-after", "more"],
                      ["-cxx-isystem", "more"], ["-stdlib++-isystem", "more"], ["--include", "Header.h"],
                      ["--imacros=Choices.h"], ["--config", "paths.cfg"], ["@inputs.rsp"],
                      ["-Xclang", "-internal-isystem", "-Xclang", "more"], ["-Xclang"],
                      ["-Wp,-I,more"], ["-D", "@more"], ["-resource-dir"], ["-fnew-unknown-input"]):
            with self.subTest(extra=extra):
                self.assertTrue(has_untracked_search(dict(arguments=managed + extra)))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_new_header_outside_the_inventory_invalidates_object_and_pcm(self):
        # A new optional file is absent from the previous .d file. Changing
        # the main file too ensures this also catches a hit on just the PCM.
        for mode in ("object", "module", "module-and-source-edit"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                for sub in ("src", "headers", "external"):
                    (root / sub).mkdir()
                source = root / "src" / "Client.cpp"
                source.write_text('#include "Gate.h"\nint Value = 1;\n')
                (root / "headers" / "Gate.h").write_text(
                    "#pragma once\n#if __has_include(<Optional.h>)\n#error UnexpectedOldResult\n#endif\n")
                (root / "headers" / "test.modulemap").write_text(
                    'module UEClingFileInputs { header "Gate.h" export * }\n')
                node = dict(id="Client", source=source.name, include_dirs=["../headers"],
                            arguments=["-std=c++20", "--include-directory=" + (root / "external").as_posix()])
                if mode != "object":
                    node["header_module_map"] = "../headers/test.modulemap"
                plan = dict(version=1, directory="src", cache="../out", worker=os.environ["UECLING_TEST_WORKER"])

                def build():
                    job = Build(root / "plan.json", plan, None, lambda message: None)
                    with locked_cache(job.cache):
                        return job.compile(node, None, "obj")

                self.assertTrue(build().is_file())
                if mode != "object":
                    self.assertTrue(list((root / "out").rglob("*.pcm")))
                optional = root / "external" / "Optional.h"
                optional.write_text("#pragma once\n")
                if mode == "module-and-source-edit":
                    source.write_text(source.read_text() + "int Other;\n")
                with self.assertRaises(ValueError):
                    build()
                self.assertTrue(any("UnexpectedOldResult" in p.read_text(errors="replace")
                                    for p in (root / "out").rglob("worker.log")))
                optional.unlink()
                self.assertTrue(build().is_file())


    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_wrapper_local_search_without_changing_include_order(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            for sub in ("src", "common", "wrappers"):
                (root / sub).mkdir()
            wrapper = root / "wrappers" / "Gate.h"
            wrapper.write_text('#include "Detail.h"\ninline constexpr int N = VALUE;\n')
            (root / "common" / "Detail.h").write_text("#define VALUE 1\n")
            module = root / "common" / "test.modulemap"
            module.write_text(f'module Wrapper {{ header "{wrapper.as_posix()}" export * }}\n')
            src = root / "src" / "Client.cpp"
            src.write_text(f'#include "{wrapper.as_posix()}"\nstatic_assert(N == 1, "RecheckSibling");\n')
            node = dict(id="Client", source=src.name, include_dirs=["../common"],
                        arguments=["-std=c++20"], header_module_map=str(module))
            plan = dict(version=1, directory="src", cache="../out", worker=os.environ["UECLING_TEST_WORKER"])

            def build():
                job = Build(root / "plan.json", plan, None, lambda message: None)
                job.module_header_roots[module] = (wrapper.parent,)
                with locked_cache(job.cache):
                    return job.compile(node, None, "obj")

            first = build()
            # Model a verified pre-upgrade index with no lookup certificate.
            obj_index = root / "out" / "obj-Client" / "current.json"
            pcm_index, = (root / "out" / "pcm").glob("*/current.json")
            for index in (obj_index, pcm_index):
                record = json.loads(index.read_text())
                record.pop("lookup_proof")
                index.write_text(json.dumps(record))
            self.assertEqual(first, build())
            self.assertIn("lookup_proof", json.loads(obj_index.read_text()))
            self.assertEqual(len(list((root / "out").rglob("*.pcm"))), 1)
            src.write_text(src.read_text() + "int More;\n")
            self.assertNotEqual(first, build())
            self.assertIn("lookup_proof", json.loads(pcm_index.read_text()))
            self.assertEqual(len(list((root / "out").rglob("*.pcm"))), 1)
            (wrapper.parent / "Detail.h").write_text("#define VALUE 2\n")
            with self.assertRaises(ValueError):
                build()
            self.assertTrue(any("RecheckSibling" in p.read_text(errors="replace")
                                for p in (root / "out").rglob("worker.log")))

    def test_escaped_header_path_with_spaces_or_a_macro_argument(self):
        from BuildIncremental import lookup_supported, untracked_file_arguments
        self.assertTrue(untracked_file_arguments(["-DROOT=<../outside/Public.h>"]))
        self.assertTrue(untracked_file_arguments(["-D", 'ROOT="../outside/Public.h"']))
        with tempfile.TemporaryDirectory() as directory:
            header = Path(directory) / "Untracked.h"
            header.write_text('#include "Space Here/../../Outside/Option.h"\n')
            self.assertFalse(lookup_supported(str(header), digest(header), False, False))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_typed_ast_rechecks_optional_files_before_returning_metadata(self):
        from BuildTypedScripts import TypedBuild
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            src = root / "src"
            (src / "UObject").mkdir(parents=True)
            (root / "extra").mkdir()
            (src / "CoreTypes.h").write_text(
                "#pragma once\nusing TCHAR=char;\nusing ANSICHAR=char;\nusing int32=int;\n#define TEXT(x) x\n"
                "#define UCLASS(...)\n#define UPROPERTY(...)\n#define GENERATED_BODY()\n"
                "class UObject { public: using ThisClass=UObject; };\nclass UClass;\nenum ETypeConstructPhase : int;\n"
                "namespace std {\n"
                "template<class A, class B> constexpr bool is_base_of_v = __is_base_of(A,B);\n"
                "template<class A, class B> constexpr bool is_same_v = __is_same(A,B);\n}\n")
            for name in ("ObjectMacros.h", "ScriptMacros.h"):
                (src / "UObject" / name).write_text("#pragma once\n")
            (src / "Probe.h").write_text(
                '#pragma once\n#include "Gate.h"\n#include "Probe.generated.h"\n'
                'UCLASS()\nclass UProbe : public UObject\n{\n    GENERATED_BODY()\npublic:\n'
                '    UPROPERTY(EditAnywhere)\n    int32 Value = 17;\n};\n')
            (src / "Gate.h").write_text('#if __has_include("../extra/Option.h")\n#error IncludeNoticed\n#endif\n')
            (src / "Probe.cpp").write_text('#include "Probe.h"\n')
            node = dict(id="Probe", source="Probe.cpp", include_dirs=["."], arguments=["-std=c++20"])
            declaration = dict(id="registration", header="Probe.h", module="ProbeScript")
            plan = dict(version=1, directory="src", cache="../out", worker=os.environ["UECLING_TEST_WORKER"])

            def generate():
                job = TypedBuild(root / "plan.json", plan)
                job.batch_reflection = True
                with locked_cache(job.cache):
                    return job.generate(declaration, node, None)

            self.assertTrue(generate()["metadata"].is_file())
            (root / "extra" / "Option.h").write_text("#pragma once\n")
            with self.assertRaises(ValueError):
                generate()
            self.assertTrue(any("IncludeNoticed" in p.read_text(errors="replace")
                                for p in (root / "out").rglob("generator.log")))

    def test_saved_proof_is_bound_to_inputs_and_configuration(self):
        from BuildIncremental import covered_queries
        with tempfile.TemporaryDirectory() as directory:
            header = Path(directory) / "Public.h"
            header.write_text('#if __has_include("Optional.h")\n#endif\n')
            record = dict(inputs={str(header): digest(header)})
            self.assertTrue(covered_queries(record, "root", [directory], (), ()))
            self.assertIn("lookup_proof", record)
            with patch("BuildIncremental.lookup_supported", side_effect=AssertionError("unexpected read")):
                self.assertTrue(covered_queries(record, "root", [directory], (), ()))
            self.assertFalse(covered_queries(record, "other", [], (), ()))
            header.write_text('#if __has_include("../other/Optional.h")\n#endif\n')
            record["inputs"][str(header)] = digest(header)
            self.assertFalse(covered_queries(record, "root", [directory], (), ()))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_source_only_edit_rechecks_hidden_lookups_in_modules(self):
        for method in ("paste", "shadow"):
            with self.subTest(method=method), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                for sub in ("src", "headers", "external"):
                    (root / sub).mkdir()
                source = root / "src" / "Client.cpp"
                source.write_text('#include "Gate.h"\nint Value = 1;\n')
                gate = root / "headers" / "Gate.h"
                if method == "paste":
                    gate.write_text('#define JOIN(a,b) a##b\n#if JOIN(__has_,include)("../external/New.h")\n'
                                    '#error StaleHeader\n#endif\n')
                else:
                    indirect = root / "external" / "Indirect.h"
                    gate.write_text(f'#include "{indirect.as_posix()}"\n')
                    (root / "headers" / "New.h").write_text("#define NEW_FILE 0\n")
                    indirect.write_text('#define WHICH "New.h"\n#include WHICH\n#if NEW_FILE\n'
                                        '#error StaleHeader\n#endif\n')
                (root / "headers" / "test.modulemap").write_text(
                    'module UEClingHiddenProbe { header "Gate.h" export * }\n')
                node = dict(id="Client", source=source.name, include_dirs=["../headers"],
                            arguments=["-std=c++20"], header_module_map="../headers/test.modulemap")
                plan = dict(version=1, directory="src", cache="../out", worker=os.environ["UECLING_TEST_WORKER"])

                def build():
                    job = Build(root / "plan.json", plan, None, lambda message: None)
                    with locked_cache(job.cache):
                        return job.compile(node, None, "obj")

                self.assertTrue(build().is_file())
                self.assertTrue(list((root / "out").rglob("*.pcm")))
                (root / "external" / "New.h").write_text("#define NEW_FILE 1\n")
                for edit in ("", "int More;\n"):
                    source.write_text(source.read_text() + edit)
                    with self.assertRaises(ValueError):
                        build()
                logs = list((root / "out").rglob("worker.log"))
                self.assertEqual(sum("StaleHeader" in p.read_text(errors="replace") for p in logs), 2)


class NativeProbeTests(unittest.TestCase):
    """Exercise real action publication with a deterministic fake -M -MG -H tool."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        for name in ("Worker.exe", "clangCppInterOp.dll", "Scan.exe", "ubt", "uht", "A.h", "B.h", "Next.h"):
            (self.root / name).touch()
        self.plan = dict(version=1, worker="Worker.exe", cache="Cache",
                         win64_ue_modules=dict(ubt="ubt", uht="uht"))
        self.submitted, self.completed, self.reports, self.expanded = [], [], [], []
        self.owner = threading.get_ident()
        self.barrier = self.failure = None
        self.index = SimpleNamespace(target={}, owner=lambda name: {"module": "Next"}, expand=self.expand,
                                     pcm_candidates=lambda trace: [trace.read_text()])
        self.nested = False

    def expand(self, node, extra, **kwargs):
        self.assertEqual(self.owner, threading.get_ident())
        node.setdefault("arguments", []).append("-DNEXT")
        self.expanded.append(node["id"])

    def scan(self, rsp, trace):
        name = json.loads(rsp.read_text())[0]
        if self.barrier:
            self.barrier.wait(timeout=5)
        self.completed.append(name)
        if name == self.failure:
            raise ValueError("failed scan")
        trace.write_text(name)
        rsp.with_suffix(".d").write_bytes(rsp.read_bytes())
        return name

    def submit(self, pool, rsp, trace, one_shot):
        self.assertEqual(self.owner, threading.get_ident())
        self.submitted.append((json.loads(rsp.read_text())[0], one_shot))
        return pool.submit(self.scan, rsp, trace)

    def dependencies(self, dep, *args, missing):
        self.assertEqual(self.owner, threading.get_ident())
        name, flags = json.loads(dep.read_text())
        paths = {self.root / (name + ".h")}
        if self.nested and name == "A":
            if "-DNEXT" in flags:
                paths.add(self.root / "Next.h")
            else:
                missing.append("Next.h")
        return paths

    def check(self, names="AAB", jobs=2, flags=()):
        def write(rsp, args):
            header = rsp.with_suffix(".cpp").read_text().split('"')[1]
            rsp.write_text(json.dumps([Path(header).stem, args]))

        def generate(target, modules, *args, **kwargs):
            self.assertEqual(self.owner, threading.get_ident())
            name = modules[0]
            return name, dict(entries={name: [str(self.root / (name + ".h"))]},
                              declarations_sha256=name, header_sizes=False)

        nodes = [dict(id=str(i), arguments=list(flags)) for i in range(len(names))]
        summary = {n["id"]: dict(matches=[dict(header=str(self.root / (name + ".h")))] if name else [],
                                  modules=[name]) for n, name in zip(nodes, names)}
        plan = dict(self.plan, objects=nodes)
        build = Build(self.root / "Plan.json", plan, None, self.reports.append)
        if jobs:
            build.scan_pool, build.scan_jobs, build.scan_executable = object(), jobs, self.root / "Scan.exe"
            build.submit_dependency_scan = self.submit
        else:
            build.run_worker = lambda mode, rsp, trace: self.scan(rsp, trace)
        with locked_cache(build.cache), patch("ResolveUeModules.uses_win32_imports", return_value=False), \
                patch("ResolveUeModules.generate", new=generate):
            with patch("ResolveUeModules.ThreadPoolExecutor", wraps=ThreadPoolExecutor) as executor:
                prepare_header_modules(build, plan, self.index, summary, write, self.dependencies)
            if jobs:
                executor.assert_called_once_with(max_workers=min(4, jobs, len(nodes)))
            else:
                executor.assert_not_called()
        return summary

    def test_join_and_order_on_cold_and_warm_builds(self):
        self.barrier = threading.Barrier(2)
        first = self.check()
        self.assertEqual(self.submitted, [("A", False), ("B", False)])
        self.assertEqual([r for r in self.reports if r.startswith("native map ")], ["native map A", "native map B"])
        self.assertEqual(first["0"]["header_module_map"], first["1"]["header_module_map"])
        self.assertEqual(first, self.check())
        self.assertEqual(len(self.submitted), 2)

    def test_join_after_nested_expansion_and_recheck_header(self):
        self.nested = True
        first = self.check()
        self.assertEqual(self.expanded, ["0", "1"])
        self.assertEqual([r[0] for r in self.submitted], ["A", "B", "A"])
        self.assertEqual(first["1"]["header_dependencies"], ["Next"])
        self.assertEqual(first, self.check())
        self.assertEqual(len(self.submitted), 3)
        (self.root / "Next.h").write_text("#define VALUE 2\n")
        self.assertEqual(first, self.check())
        self.assertEqual([r[0] for r in self.submitted], ["A", "B", "A", "A"])

    def test_drain_failed_batch_and_retry(self):
        self.barrier = threading.Barrier(2)
        self.failure = "A"
        with self.assertRaisesRegex(ValueError, "failed scan"):
            self.check()
        self.assertCountEqual(self.completed, ["A", "B"])
        self.assertFalse(list((self.root / "Cache").glob("native-map-*/current.json")))
        self.failure = None
        self.check()
        self.assertEqual(len(self.submitted), 4)

    def test_unknown_driver_input_always_probes_with_a_fresh_worker(self):
        for _ in range(2):
            self.check("A", jobs=1, flags=["--include-directory=extra"])
        self.assertEqual(self.submitted, [("A", True), ("A", True)])

    def test_bounded_single_and_serial_paths(self):
        self.check("A", jobs=1)
        self.check("B", jobs=1, flags=["-Iuntracked"])
        self.assertEqual(self.submitted, [("A", False), ("B", True)])
        self.check("AAAAB", jobs=12, flags=["-DNEW"])
        self.assertEqual(self.submitted[-2:], [("A", False), ("B", False)])
        self.check(["A", "", "B"], jobs=0)
        self.assertEqual(self.completed[-2:], ["A", "B"])
        self.assertEqual(len(self.submitted), 4)


class ModuleTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.target = dict(Platform="Win64", Configuration="Development", Name="SampleEditor",
                           Modules={}, Binaries=[])
        self.uht = dict(TargetName="SampleEditor", Modules=[])

    def test_generated_map_is_stable_and_repairs_a_damaged_file(self):
        plan = dict(version=1, cache="cache", worker="unused.exe")
        build = Build(self.root / "plan.json", plan, None, self.fail)
        first, second = self.root / "first", self.root / "second"
        first.mkdir()
        second.mkdir()
        text = 'module Example { header "D:/Public/Example.h" }\n'
        with locked_cache(build.cache):
            path = build.publish_generated_map(first, text)
            expected = digest(path)
            stamp = path.stat()
            self.assertEqual(build.publish_generated_map(second, text), path)
            self.assertEqual(path.stat().st_ino, stamp.st_ino)
            self.assertEqual(path.stat().st_mtime_ns, stamp.st_mtime_ns)
            changed = build.publish_generated_map(second, text.replace("Example.h", "Other.h"))
            self.assertNotEqual(path, changed)
            self.assertEqual(digest(path), expected)

            path.write_bytes(b"truncated")
            retry = Build(self.root / "plan.json", plan, None, self.fail)
            self.assertNotEqual(retry.file_hash(path), expected)
            self.assertEqual(retry.publish_generated_map(first, text), path)
            self.assertEqual(retry.file_hash(path), expected)
            self.assertEqual(digest(path), expected)

    def test_audit_imports_checks_provider_and_names_without_loading_the_dll(self):
        self.module("Sample")
        path = self.root / "Binaries/Win64/UnrealEditor-Sample.dll"
        library = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/Sample/UnrealEditor-Sample.lib"
        for p in (path, library):
            p.parent.mkdir(parents=True)
            p.touch()
        self.target["Binaries"] = [dict(Type="DynamicLinkLibrary", File=str(path), Modules=["Sample"])]
        index = self.index()
        self.assertEqual(probe(index, "Missing", self.root, "worker", self.root)["status"], "no_target_dll")
        dll = index.binaries["Sample"].name
        nm = "__imp_?Do@FPlain@@QEAAXXZ\n__imp_Data\nother\n"
        member = b"\0\0\0\1\0\0\0\0__imp_?Do@FPlain@@QEAAXXZ\0"
        library.write_bytes(b"!<arch>\n" + b"/".ljust(48) + str(len(member)).encode().ljust(10) + b"\x60\n" + member)
        exports = "  Name: ?Do@FPlain@@QEAAXXZ\n  Name: Data\n  Name: \n  RVA: 125\n  Name: Extra\n"
        imports = f"  Name: {dll}\n  Symbol: ?Do@FPlain@@QEAAXXZ (4)\n  Symbol: Data (5)\n"

        def run(provided, linked):
            with patch("AuditUeImports.invoke", side_effect=[nm, provided, "", linked]) as tool:
                result = probe(index, "Sample", self.root, "worker", self.root)
                self.assertEqual(tool.call_args_list[2].args[:2], ("worker", "--link"))
                return result

        result = run(exports, imports)
        self.assertEqual(result["status"], "verified")
        self.assertEqual(result["imported"], 2)
        self.assertEqual(result["cpp_imports"], 1)
        self.assertEqual(result["dll_only"], ["Extra"])
        self.assertEqual(run(exports, imports.replace(dll, "Other.dll"))["status"], "failed")
        self.assertEqual(run(exports.replace("Data", "Changed"), imports)["missing_exports"], ["Data"])
        self.assertEqual(run(exports, imports.replace("Data", "Changed"))["missing_imports"], ["Data"])
        library.write_bytes(b"missing symbol table")
        self.assertEqual(run(exports, imports)["missing_cpp"], ["?Do@FPlain@@QEAAXXZ"])

    def test_live_coding_macro_must_match_coreuobject_layout(self):
        dll = self.root / "Binaries/Win64/UnrealEditor-CoreUObject.dll"
        self.target["Binaries"] = [dict(Type="DynamicLinkLibrary", File=str(dll), Modules=["CoreUObject"])]
        index = ModuleIndex(self.target, self.uht)
        header = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/CoreUObject/Definitions.h"
        header.parent.mkdir(parents=True)
        off = dict(id="Off", arguments=["-DWITH_LIVE_CODING=0"])
        on = dict(id="On", arguments=["/D", "WITH_LIVE_CODING=1"])
        check_ufunction_layout(index, [off, on])  # no evidence from the engine
        header.write_text("#define WITH_LIVE_CODING 1\n", encoding="utf-8-sig")
        check_ufunction_layout(index, [on, dict(id="Standalone")])
        with self.assertRaisesRegex(ValueError, "UFunction layout mismatch for Off"):
            check_ufunction_layout(index, [on, off])
        header.write_text("#define WITH_LIVE_CODING 0\n")
        check_ufunction_layout(index, [off])
        with self.assertRaisesRegex(ValueError, "UFunction layout mismatch for On"):
            check_ufunction_layout(index, [on])

    def test_registration_scan_needs_exact_generated_source(self):
        directory = self.root / "registration"
        directory.mkdir()
        source = directory / "Widget.generated.cpp"
        source.write_text('#include "A.h"\n#define GENERATED 1\n#include "B.h"\n')
        self.assertIsNone(scan_identity(source, None))
        self.assertIsNone(scan_identity(source, self.root))
        first = scan_identity(source, directory)
        self.assertTrue(first.startswith("registration:"))
        source.write_text(source.read_text().replace("B.h", "C.h"))
        self.assertNotEqual(first, scan_identity(source, directory))
        self.assertEqual(unresolved_names((str(source), "A.h", "Z.h", "A.h")), ("A.h", "Z.h"))

    def module(self, name):
        folder = self.root / "Source" / name
        public = folder / "Public"
        public.mkdir(parents=True)
        self.target["Modules"][name] = dict(Type="CPlusPlus", Directory=str(folder),
            PublicIncludePaths=[str(public)], PublicDependencyModules=[], PublicDefinitions=[])
        return public

    def index(self):
        return ModuleIndex(self.target, self.uht)

    def test_ubt_short_name_stays_in_the_matching_target(self):
        name = "MaterialShaderQualitySettings"
        dll = self.root / "Binaries/Win64" / f"UnrealEditor-{name}.dll"
        dll.parent.mkdir(parents=True)
        dll.touch()
        self.target["Binaries"] = [dict(Type="DynamicLinkLibrary", File=str(dll), Modules=[name])]
        index = self.index()
        root = self.root / "Intermediate/Build/Win64/x64/UnrealEditor"
        lib = root / "Development/MSQS" / dll.with_suffix(".lib").name
        lib.parent.mkdir(parents=True)
        other = root / "DebugGame/MSQS" / lib.name
        other.parent.mkdir(parents=True)
        other.write_bytes(b"!<arch>\n" + dll.name.encode() + b"\0")
        with self.assertRaisesRegex(ValueError, "No matching import library"):
            index.library(name)
        lib.write_bytes(b"!<arch>\nUnrealEditor-Unrelated.dll\0")
        with self.assertRaisesRegex(ValueError, "does not identify"):
            index.library(name)
        lib.write_bytes(other.read_bytes())
        self.assertEqual(index.library(name), str(lib))
        stale = lib.parent.parent / "Obsolete" / lib.name
        stale.parent.mkdir()
        stale.write_bytes(lib.read_bytes())
        with self.assertRaisesRegex(ValueError, "Ambiguous import library"):
            index.library(name)
        normal = lib.parent.parent / name / lib.name
        normal.parent.mkdir()
        normal.touch()
        self.assertEqual(index.library(name), str(normal))

    def test_ubt_binary_subfolder_and_short_name(self):
        name = "AndroidDeviceDetection"
        dll = self.root / "Plugin/Binaries/Win64/Android" / f"UnrealEditor-{name}.dll"
        dll.parent.mkdir(parents=True)
        dll.touch()
        self.target["Binaries"] = [dict(Type="DynamicLinkLibrary", File=str(dll), Modules=[name])]
        index = self.index()
        dev = self.root / "Plugin/Intermediate/Build/Win64/x64/UnrealEditor/Development"
        wrong = dev / name / dll.with_suffix(".lib").name
        wrong.parent.mkdir(parents=True)
        wrong.touch()
        with self.assertRaisesRegex(ValueError, "No matching import library"):
            index.library(name)
        lib = dev / "Android/ADD" / wrong.name
        lib.parent.mkdir(parents=True)
        lib.write_bytes(b"!<arch>\n" + dll.name.encode() + b"\0")
        self.assertEqual(index.library(name), str(lib))
        index.binaries[name] = dll.parent.parent / ".." / "Win64/Android" / dll.name
        with self.assertRaisesRegex(ValueError, "Unexpected Win64 module DLL"):
            index.library(name)

    def test_non_reflected_ambiguous_and_private(self):
        a = self.module("Alpha")
        (a / "Plain.h").touch()
        (a.parent / "Private").mkdir()
        (a.parent / "Private" / "Hidden.h").touch()
        match = self.index().owner("Plain.h")
        self.assertEqual(match["module"], "Alpha")
        self.assertFalse(match["uht"])
        (self.module("Beta") / "Plain.h").touch()
        with self.assertRaisesRegex(ValueError, "Ambiguous UE include.*Alpha.*Beta"):
            self.index().owner("Plain.h")
        with self.assertRaisesRegex(ValueError, "No UE public header"):
            self.index().owner("Hidden.h")
        with self.assertRaisesRegex(ValueError, "non-module"):
            self.index().owner("../Private/Hidden.h")

    def test_global_engine_source_root_does_not_become_a_module(self):
        source = self.root / "Engine/Source"
        core = source / "Runtime/Core"
        public = core / "Public"
        public.mkdir(parents=True)
        self.target["Modules"]["Core"] = dict(Type="CPlusPlus", Directory=str(core),
            PublicIncludePaths=[str(public)], PublicDependencyModules=[], PublicDefinitions=[])
        index = self.index()
        obj = dict(include_dirs=[str(public)])
        index.add_engine_source(obj)
        index.add_engine_source(obj)
        self.assertEqual(obj["include_dirs"], [str(public), str(source)])
        self.assertNotIn(source, index.roots)
        self.assertIsNone(index.native_header(source / "Runtime/Core/Internal/Helper.h"))
        self.target["Modules"]["Core"]["Directory"] = str(self.root / "Source/Core")
        untouched = {}
        self.index().add_engine_source(untouched)
        self.assertEqual(untouched, {})

    def test_public_paths_and_cycle(self):
        a, b, c, d = map(self.module, ("Alpha", "Beta", "OnlyHeaders", "Unused"))
        generated = self.root / "Gen"
        generated.mkdir()
        (a / "Widget.h").touch()
        self.uht["Modules"].append(dict(Name="Alpha", BaseDirectory=str(a.parent),
            OutputDirectory=str(generated), PublicHeaders=[str(a / "Widget.h")]))
        mods = self.target["Modules"]
        mods["Alpha"].update(PublicDependencyModules=["Beta"], PublicDefinitions=["EXISTING=1"])
        mods["Beta"].update(PublicDependencyModules=["Alpha"], PublicIncludePathModules=["OnlyHeaders"])
        mods["OnlyHeaders"].update(PublicDependencyModules=["Unused"], PublicIncludePathModules=["Beta"],
                                   PublicDefinitions=["VISIBLE_THROUGH_HEADER=1", "EXISTING=2"])
        index = self.index()
        self.assertTrue(index.owner("Widget.h")["uht"])
        obj = dict(arguments=["-DEXISTING=0"])
        index.expand(obj, ["Alpha"])
        self.assertEqual(obj["include_dirs"], list(map(str, [a, generated, b, c])))
        self.assertIn("-DBETA_API=DLLIMPORT", obj["arguments"])
        self.assertIn("-DONLYHEADERS_API=DLLIMPORT", obj["arguments"])
        self.assertIn("-DONLYHEADERS_NON_ATTRIBUTED_API=DLLIMPORT", obj["arguments"])
        self.assertIn("-DVISIBLE_THROUGH_HEADER=1", obj["arguments"])
        self.assertNotIn("-DUNUSED_API=DLLIMPORT", obj["arguments"])
        self.assertNotIn("-DEXISTING=2", obj["arguments"])
        self.assertEqual(list(index.public_dependencies(["Alpha"])), ["Alpha", "Beta"])
        self.assertNotIn("-DEXISTING=1", obj["arguments"])

    def test_reflection_probe_keeps_shared_uobject_entry_order(self):
        def match(module, include):
            return dict(module=module, include=include, header=str(self.root / module / include))

        obj = match("CoreUObject", "UObject/Object.h")
        macros = match("CoreUObject", "UObject/ObjectMacros.h")
        package = match("CoreUObject", "UObject/Package.h")
        widget = match("UMG", "Blueprint/UserWidget.h")
        owner = dict(matches=[obj, macros, match("CoreUObject", "UObject/Other.h"), widget])
        plain = dict(modules=["CoreUObject", "UMG"], matches=[package, widget])
        cross = dict(plain, matches=[obj, macros, *plain["matches"]])
        expected = [Path(m["header"]) for m in cross["matches"]]
        self.assertEqual(native_probe_headers(plain, owner), expected)
        self.assertEqual(native_probe_headers(cross, owner), expected)
        self.assertEqual(native_probe_headers(plain), expected[2:])
        ui = dict(modules=["UMG"], matches=[widget])
        self.assertEqual(native_probe_headers(ui, owner), [Path(widget["header"])])
        self.assertEqual(plain["matches"], [package, widget])

    def test_uht_probe_keeps_object_when_a_handwritten_class_becomes_owner(self):
        def item(name):
            return dict(module="CoreUObject", include="UObject/" + name, header="UE/UObject/" + name)
        obj, macros, generated = map(item, ("Object.h", "ObjectMacros.h", "GeneratedCppIncludes.h"))
        common = dict(module="Core", include="CoreMinimal.h", header="Core/CoreMinimal.h")
        original = dict(modules=["Core", "CoreUObject"], matches=[macros, common])
        extra = dict(original, matches=[obj, macros, common])
        prelude = [Path(obj["header"]), Path(generated["header"])]
        expected = [prelude[0], Path(macros["header"]), prelude[1], Path(common["header"])]
        for owner in (original, extra):
            self.assertEqual(native_probe_headers(original, owner, prelude), expected)
            self.assertEqual(native_probe_headers(extra, owner, prelude), expected)
        a, b = item("A.h"), item("B.h")
        for first, second in ((a, b), (b, a)):
            other = dict(original, matches=[first, second])
            self.assertEqual(native_probe_headers(other, extra, prelude)[-2:],
                             [Path(first["header"]), Path(second["header"])])
        self.assertEqual(native_probe_headers(original, None, prelude),
                         [Path(macros["header"]), Path(common["header"])])
        self.assertEqual(original["matches"], [macros, common])

    def test_second_script_header_keeps_the_reflection_probe(self):
        names = ["GarbageCollection.h", "Reload.h", "GeneratedCppIncludes.h"]
        registered = [dict(module="CoreUObject", include="UObject/" + h, header="UE/UObject/" + h) for h in names]
        prelude = [Path(item["header"]) for item in registered]
        obj = dict(module="CoreUObject", include="UObject/Object.h", header="UE/UObject/Object.h")
        types = dict(module="Core", include="CoreTypes.h", header="Core/CoreTypes.h")
        base = dict(module="Core", include="CoreMinimal.h", header="Core/CoreMinimal.h")
        owner = dict(modules=["Core", "CoreUObject"], matches=[base, obj, types])
        registration = dict(owner, matches=[types, *registered, base, obj])
        self.assertEqual(native_probe_headers(owner, owner, prelude),
                         native_probe_headers(registration, owner, prelude))
        self.assertEqual(native_probe_headers(dict(modules=["Core"], matches=[base]), owner, prelude),
                         [Path(base["header"])])

    def test_binary_and_target_checks(self):
        self.module("Alpha")
        self.uht["TargetName"] = "OtherEditor"
        with self.assertRaisesRegex(ValueError, "same Editor"):
            self.index()
        self.uht["TargetName"] = "SampleEditor"
        dll = self.root / "Binaries/Win64/UnrealEditor-Alpha.dll"
        dll.parent.mkdir(parents=True)
        self.target["Binaries"].append(dict(Type="DynamicLinkLibrary", File=str(dll), Modules=["Alpha"]))
        with self.assertRaisesRegex(ValueError, "module DLL"):
            self.index().library("Alpha")
        dll.touch()
        with self.assertRaisesRegex(ValueError, "import library"):
            self.index().library("Alpha")
        lib = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/Alpha/UnrealEditor-Alpha.lib"
        lib.parent.mkdir(parents=True)
        lib.touch()
        self.assertEqual(self.index().library("Alpha"), str(lib))

    def test_scan_only_removes_incremental_parser_switch(self):
        args = ["-DVALUE=1", "-Xclang", "-fincremental-extensions", "-Xclang", "-fno-spell-checking"]
        result = scan_args(dict(arguments=args), Path)
        self.assertEqual(result[-3:], ["-DVALUE=1", "-Xclang", "-fno-spell-checking"])
        self.assertNotIn("-fincremental-extensions", result)
        self.assertIn("-fincremental-extensions", args)

    def test_observed_public_path_through_intermediate_module(self):
        top, bridge, base, hidden = map(self.module, ("Widget", "Bridge", "Base", "Hidden"))
        self.target["Modules"]["Widget"].update(PublicDependencyModules=["Bridge"],
                                                PrivateDependencyModules=["Base", "Hidden"])
        self.target["Modules"]["Bridge"]["PublicDependencyModules"] = ["Base"]
        for path in (top, base, hidden):
            (path / "Entry.h").write_text("#pragma once\n")
        trace = self.root / "includes.log"
        trace.write_text(f". {top / 'Entry.h'}\n.. {base / 'Entry.h'}\n.. {hidden / 'Entry.h'}\n")
        index = self.index()
        self.assertEqual([m["module"] for m in index.visible_entries(trace)], ["Widget"])
        selected = index.pcm_candidates(trace)
        self.assertEqual(selected, ["Base", "Widget"])
        mapping, report = generate(self.target, selected, [trace], transitive=True)
        self.assertIn("use UEBase", mapping)
        self.assertNotIn("Hidden", mapping)
        self.assertEqual(report["entries"]["Base"][(base / "Entry.h").as_posix()], ["Widget"])
        self.assertEqual(self.target["Modules"]["Widget"]["PublicDependencyModules"], ["Bridge"])

    def test_compact_scan_reports_follow_both_outputs_and_isolate_edits(self):
        class Build:
            file_hash = staticmethod(digest)

        a, b = self.module("First"), self.module("Other")
        trace, deps = self.root / "trace.log", self.root / "scan.d"
        scan = dict(trace=trace, dependencies=deps)
        index = self.index()

        def read():
            return index.scan_report(Build(), scan, lambda p: p.read_text().splitlines())

        trace.write_text(f". {a / 'Entry.h'}\n", encoding="utf-8")
        deps.write_text("A.h\n")
        original = trace.stat().st_mtime_ns
        with patch.object(index, "entries_for_trace", wraps=index.entries_for_trace) as parse:
            items, missing = read()
            self.assertEqual(missing, ("A.h",))
            items[0]["module"] = "Edited"
            self.assertEqual(read()[0][0]["module"], "First")
            self.assertEqual(parse.call_count, 1)
            deps.write_text("B.h\n")
            self.assertEqual(read()[1], ("B.h",))
            trace.write_text(f". {b / 'Entry.h'}\n", encoding="utf-8")
            os.utime(trace, ns=(original, original))
            self.assertEqual(read()[0][0]["module"], "Other")
            self.assertEqual(parse.call_count, 3)

    def test_parent_components_still_resolve_each_scan(self):
        class Build:
            file_hash = staticmethod(digest)

        root = self.module("First")
        (root / "Sub").mkdir()
        (root / "Entry.h").touch()
        trace = self.root / "trace.log"
        trace.write_text(f". {root / 'Sub/../Entry.h'}\n", encoding="utf-8")
        index = self.index()
        entries, _ = index.scan_report(Build(), dict(trace=trace, dependencies=trace), lambda p: [])
        self.assertEqual(entries[0]["module"], "First")
        self.assertFalse(index.scan_reports)

    def test_trace_memo_preserves_spelling_depth_and_bad_paths(self):
        header = self.root / "Test.h"
        other = self.root / "TEST.h"
        lines = (f". {header}\n.. {other}\n... {header}\n") * 2
        items = [(d, str(p)) for d, p in parse_includes(lines)]
        self.assertEqual(items, [(1, str(header)), (2, str(other)), (3, str(header))] * 2)
        with self.assertRaisesRegex(ValueError, "normalized"):
            list(parse_includes(lines + ". Test.h\n"))
        with self.assertRaisesRegex(ValueError, "normalized"):
            list(parse_includes(lines + f". {self.root / 'Sub/../Test.h'}\n"))
        aliases = f". {self.root / 'Sub/../Test.h'}\n" * 2
        with patch.object(Path, "resolve", side_effect=[header, other]) as resolve:
            items = list(parse_includes(aliases, resolve_parents=True))
        self.assertEqual(resolve.call_count, 2)
        self.assertEqual([str(p) for _, p in items], [str(header), str(other)])

    def test_owner_is_the_nearest_public_root_in_each_selection(self):
        outer = self.module("Outer")
        inner = outer / "Sub"
        root = inner / "Public"
        root.mkdir(parents=True)
        self.target["Modules"]["Inner"] = dict(Type="CPlusPlus", Directory=str(inner),
            PublicIncludePaths=[str(root)], PublicDependencyModules=[], PublicDefinitions=[])
        first, second = outer / "Outer.h", root / "Inner.h"
        for name in (first, second):
            name.write_text("#pragma once\n")
        trace = self.root / "input.log"
        trace.write_text(f". {first}\n. {second}\n. {second}\n", encoding="utf-8")
        for names in (["Outer"], ["Inner", "Outer"], ["Outer"]):
            _, report = generate(self.target, names, [trace])
            entries = report["entries"]
            self.assertIn(first.as_posix(), entries["Outer"])
            self.assertIn(second.as_posix(), entries["Inner" if "Inner" in names else "Outer"])
            self.assertEqual(sum(map(len, entries.values())), 2)

    def test_header_marker_must_still_be_a_complete_word_and_is_reread(self):
        header = self.root / "Entry.h"
        for value in ["HEADER_UNIT_SKIP", "HEADER_UNIT_UNSUPPORTED", "xHEADER_UNIT_SKIP",
                      "HEADER_UNIT_SKIP2", "HEADER_UNIT", ""]:
            header.write_text("#pragma once\n// " + value + "\n", encoding="utf-8-sig")
            expected = "header unit marker" if value in ("HEADER_UNIT_SKIP", "HEADER_UNIT_UNSUPPORTED") else None
            self.assertEqual(textual_reason(header), expected)

    def test_automatic_map_follows_reverse_includes_through_textual_files(self):
        core = self.module("Core")
        trace = self.module("TraceLog")
        game = self.module("Game")
        self.target["Modules"]["Core"]["PublicDependencyModules"] = ["TraceLog"]
        self.target["Modules"]["Game"]["PublicDependencyModules"] = ["Core"]
        a, b, c = core / "Platform.h", trace / "Config.h", game / "Game.h"
        for p in (a, b, c):
            p.write_text("#pragma once\n")
        middle = self.root / "Game.generated.h"
        sample = self.root / "trace.txt"
        # The last include is reported by -fshow-skipped-includes. It is
        # absent from TraceLog's public UBT dependencies but required by Clang.
        sample.write_text(f". {c}\n.. {a}\n... {b}\n.... {middle}\n..... {a}\n")
        selected = ["Core", "Game", "TraceLog"]
        mapping, info = generate(self.target, selected, [sample], transitive=True, automatic=True)
        self.assertEqual(list(info["entries"]), ["Core", "Game"])
        self.assertNotIn("UETraceLog", mapping)
        self.assertIn("use UECore", mapping)
        self.assertEqual(info["textual_modules"], {"TraceLog": "include cycle: Core -> TraceLog -> Core"})
        self.assertIn("include cycle", info["textual"][b.as_posix()])
        sample.write_text(f". {c}\n.. {a}\n... {b}\n")
        again, info = generate(self.target, selected, [sample], transitive=True, automatic=True)
        self.assertIn("module UETraceLog", again)
        self.assertFalse(info["textual_modules"])

    def test_only_affected_automatic_slate_imports_stay_textual(self):
        slate = self.module("Slate")
        slate_core = self.module("SlateCore")
        inputs = self.module("InputCore")
        details = self.module("PropertyEditor")
        action = slate / "Framework/Commands/UIAction.h"
        events = slate_core / "Input/Events.h"
        key = inputs / "InputCoreTypes.h"
        editor = details / "PropertyEditorModule.h"
        for p in (action, events, key, editor):
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text("#pragma once\n")
        self.target["Modules"]["SlateCore"]["PublicDependencyModules"] = ["InputCore"]
        trace = self.root / "trace.txt"
        trace.write_text(f". {events}\n.. {key}\n. {editor}\n.. {action}\n... {events}\n")
        pair = ["SlateCore", "InputCore", "PropertyEditor"]
        mapping, info = generate(self.target, pair, [trace], automatic=True)
        self.assertEqual(list(info["entries"]), ["SlateCore"])
        self.assertEqual(set(info["textual_modules"]), {"PropertyEditor", "InputCore"})
        self.assertNotIn("use UEInputCore", mapping)
        self.assertFalse(generate(self.target, pair, [trace])[1]["textual_modules"])
        trace.write_text(f". {events}\n. {key}\n. {editor}\n")
        self.assertFalse(generate(self.target, pair, [trace], automatic=True)[1]["textual_modules"])

    def test_slate_imports_textual_events_without_a_slate_core_pcm(self):
        action = self.module("Slate") / "Action.h"
        events = self.module("SlateCore") / "Input/Events.h"
        key = self.module("InputCore") / "InputCoreTypes.h"
        for path in (action, events, key):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#pragma once\n")
        self.target["Modules"]["Slate"]["PublicDependencyModules"] = ["InputCore"]
        trace = self.root / "events.txt"
        trace.write_text(f". {action}\n.. {events}\n... {key}\n")
        mapping, info = generate(self.target, ["Slate", "InputCore"], [trace], automatic=True)
        self.assertEqual(set(info["textual_modules"]), {"InputCore"})
        self.assertIn("module UESlate", mapping)
        self.assertNotIn("UEInputCore", mapping)

    def test_spline_destructor_uses_textual_interface_only_on_affected_edge(self):
        engine = self.module("Engine")
        geometry = self.module("GeometryCore")
        spline = engine.parent / "Classes/Curves/Spline.h"
        interface = geometry / "Splines/SplineInterfaces.h"
        for path in (spline, interface):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#pragma once\n")
        self.target["Modules"]["Engine"]["PublicIncludePaths"].append(str(engine.parent / "Classes"))
        self.target["Modules"]["Engine"]["PublicDependencyModules"] = ["GeometryCore"]
        trace = self.root / "spline.txt"
        pair = ["Engine", "GeometryCore"]
        trace.write_text(f". {spline}\n.. {interface}\n")
        mapping, info = generate(self.target, pair, [trace], automatic=True)
        self.assertEqual(set(info["textual_modules"]), {"GeometryCore"})
        self.assertIn("module UEEngine", mapping)
        self.assertNotIn("UEGeometryCore", mapping)
        self.assertFalse(generate(self.target, pair, [trace])[1]["textual_modules"])
        trace.write_text(f". {spline}\n. {interface}\n")
        self.assertFalse(generate(self.target, pair, [trace], automatic=True)[1]["textual_modules"])

    def test_check_state_return_type_through_slate_without_property_editor(self):
        action = self.module("Slate") / "Framework/Commands/UIAction.h"
        types = self.module("SlateCore") / "Styling/SlateTypes.h"
        for path in (action, types):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#pragma once\n")
        self.target["Modules"]["Slate"]["PublicDependencyModules"] = ["SlateCore"]
        trace = self.root / "action.txt"
        trace.write_text(f". {action}\n.. {types}\n")
        mapping, info = generate(self.target, ["Slate", "SlateCore"], [trace], automatic=True)
        self.assertEqual(set(info["textual_modules"]), {"SlateCore"})
        self.assertIn("module UESlate", mapping)
        self.assertNotIn("UESlateCore", mapping)
        trace.write_text(f". {action}\n. {types}\n")
        self.assertFalse(generate(self.target, ["Slate", "SlateCore"], [trace], automatic=True)[1]["textual_modules"])

    def test_slate_core_weak_pointer_in_details_registration(self):
        slate = self.module("SlateCore")
        obj = self.module("CoreUObject")
        details = self.module("PropertyEditor")
        meta = slate / "Types/ReflectionMetadata.h"
        weak = obj / "UObject/WeakObjectPtr.h"
        window = slate / "Widgets/SWindow.h"
        editor = details / "PropertyEditorModule.h"
        for p in (meta, weak, window, editor):
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text("#pragma once\n")
        trace = self.root / "trace.txt"
        modules = ["CoreUObject", "SlateCore", "PropertyEditor"]
        trace.write_text(f". {weak}\n. {window}\n. {editor}\n.. {window}\n... {meta}\n.... {weak}\n")
        opts = dict(automatic=True, with_ue_reflection=False)
        _, info = generate(self.target, modules, [trace], **opts)
        self.assertEqual(list(info["entries"]), ["CoreUObject"])
        self.assertIn("FWeakObjectPtr", info["textual_modules"]["SlateCore"])
        trace.write_text(f". {weak}\n. {window}\n.. {meta}\n... {weak}\n")
        _, info = generate(self.target, modules[:2], [trace], **opts)
        self.assertEqual(set(info["entries"]), set(modules[:2]))

    def test_weak_metadata_in_editor_mode_widget_and_registry(self):
        meta = self.module("SlateCore") / "Types/ReflectionMetadata.h"
        weak = self.module("CoreUObject") / "UObject/WeakObjectPtr.h"
        mode = self.module("UnrealEd") / "EdMode.h"
        widget = self.module("Slate") / "Widgets/Layout/SWidgetSwitcher.h"
        window = meta.parents[1] / "Widgets/SWindow.h"
        for path in (meta, weak, mode, widget, window):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#pragma once\n")
        trace = self.root / "trace.txt"
        for owner, header in (("SlateCore", window), ("Slate", widget)):
            with self.subTest(owner=owner):
                trace.write_text(f". {weak}\n. {mode}\n.. {weak}\n. {header}\n.. {meta}\n... {weak}\n")
                modules = ["CoreUObject", "UnrealEd", owner]
                opts = dict(automatic=True, with_ue_reflection=False)
                _, info = generate(self.target, modules, [trace], **opts)
                self.assertEqual(set(info["entries"]), {"UnrealEd", "CoreUObject"})
                self.assertIn("FWeakObjectPtr", info["textual_modules"][owner])
                trace.write_text(f". {weak}\n. {mode}\n.. {weak}\n. {header}\n")
                _, info = generate(self.target, modules, [trace], **opts)
                self.assertEqual(set(info["entries"]), set(modules))

    def test_editor_widget_weak_pointer_when_action_is_also_imported(self):
        meta = self.module("SlateCore") / "Types/ReflectionMetadata.h"
        weak = self.module("CoreUObject") / "UObject/WeakObjectPtr.h"
        mode = self.module("UnrealEd") / "EdMode.h"
        slate = self.module("Slate")
        widget = slate / "Widgets/Layout/SWidgetSwitcher.h"
        action = slate / "Framework/Commands/UIAction.h"
        core = self.module("Core") / "CoreMinimal.h"
        for path in (meta, weak, mode, widget, action, core):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#pragma once\n")
        trace = self.root / "trace.txt"
        inputs = f". {weak}\n. {mode}\n.. {weak}\n. {widget}\n.. {meta}\n... {weak}\n. {action}\n"
        opts = dict(automatic=True, with_ue_reflection=False)
        modules = ["Core", "CoreUObject", "UnrealEd", "Slate"]
        trace.write_text(inputs + f". {core}\n")
        _, info = generate(self.target, modules, [trace], **opts)
        self.assertEqual(set(info["textual_modules"]), {"Slate"})
        trace.write_text(inputs + f". {core}\n.. {weak}\n... {core}\n")
        _, info = generate(self.target, modules, [trace], **opts)
        self.assertEqual(set(info["textual_modules"]), {"CoreUObject"})

    def test_discovery_cache_rejects_nontrivial_preprocessor_inputs(self):
        src = self.root / "test.cpp"
        single = '#include "Blueprint/UserWidget.h"\n'
        src.write_bytes((single + 'int f() { return 42; }\n').encode())
        self.assertEqual(plain_prefix(src), single)
        for case in ['#include HEADER\n', '#if 0\n' + single + '#endif\n',
                     single + 'int x;\n#include OTHER\n', single + '%:include "Other.h"\n',
                     single + '??=include "Other.h"\n', single + '#define LOCAL 1\n',
                     single + '??/\n%:include "Other.h"\n',
                     single + 'int x;\\ \t\r\nint y;\n', single + 'int x;\\\nint y;\n',
                     '// comment\\\n' + single, '/* tail */\n' + single + 'x\\',
                     single + '%\\\n:include "Other.h"\n',
                     single + '\\\n#include "Other.h"\n']:
            src.write_bytes(case.encode())
            self.assertIsNone(plain_prefix(src), case)

    def test_local_switches_keep_the_exact_source_prefix(self):
        src = self.root / "Guarded.cpp"
        block = '#define A 1\n#include "Settings.h"\n#undef A\n'
        for front in (block, block.replace("A 1", "A"), block.replace("\n", "\r\n"),
                      '#include "Main.h"\n# define B 20 // config\n' + block + '# undef B\n'):
            for body in ("int f(){return 1;}\n", "#if WITH_EDITOR\nint editor;\n#endif\n"):
                src.write_bytes((front + body).encode())
                self.assertEqual(plain_prefix(src), front + (body if "#" in body else ""))
        for bad in (block.replace("A 1", "A OTHER"), block.replace("A 1", "A() 1"),
                    block.replace('"Settings.h"', "HEADER"), block.replace("#undef A", "#undef OTHER"),
                    block.replace("#undef A", ""), block + "#undef A\n",
                    '#include "Other.h"\n#define A 1\n#undef A\n',
                    "#define A 0\n" + block, block + 'int n;\n#include OTHER\n',
                    block + '#if __has_include("late.h")\n#endif\n',
                    block.replace("#include", "#inc\\\nlude")):
            src.write_bytes(bad.encode())
            self.assertIsNone(plain_prefix(src), bad)

    def test_dont_attach_a_witness_to_a_source_edited_during_discovery(self):
        from BuildIncremental import dependency_names, write_response
        from ResolveUeModules import scan_entries
        scripts = self.root / "Scripts"
        scripts.mkdir()
        src = scripts / "Main.cpp"
        src.write_text('#include "Gate.h"\nint x = 1;\n')
        for name in ("Worker.exe", "clangCppInterOp.dll", "Gate.h"):
            (scripts / name).write_text("// placeholder\n")
        node = dict(id="Main", source=str(src), arguments=[])
        plan = dict(version=1, directory="Scripts", cache="../Cache", worker="Worker.exe")
        build = Build(self.root / "plan.json", plan, None, self.fail)

        def simulate_edit(mode, rsp, log):
            rsp.with_suffix(".d").write_text(f'UEClingDependencies: "{src.as_posix()}"\n')
            log.write_text("")
            src.write_text('#include "Gate.h"\nint x = 2;\n')

        with locked_cache(build.cache), patch.object(build, "run_worker", simulate_edit):
            with self.assertRaisesRegex(ValueError, "Unstable discovery input"):
                scan_entries(build, node, build.cache, True, write_response, dependency_names)
        self.assertFalse((build.cache / "include-scan-Main" / "current.json").exists())

    def discover(self, source, flags=(), *, registration_headers=()):
        from BuildIncremental import dependency_names, write_response
        from ResolveUeModules import scan_entries
        plan = dict(version=1, directory="Scripts", cache="../cache", worker=os.environ["UECLING_TEST_WORKER"])
        node = dict(id=source.stem, source=str(source), arguments=["-std=c++20", *flags])
        events = []
        build = Build(self.root / "plan.json", plan, None, events.append)
        if registration_headers:
            build.registration_directory = source.parent
            build.registration_header_roots = registration_headers
        with locked_cache(build.cache):
            result = scan_entries(build, node, build.cache, True, write_response, dependency_names)
        return events, set(map(Path, dependency_names(result["dependencies"])))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_missing_outside_file_does_not_stay_missing(self):
        scripts = self.root / "Scripts"
        shared = self.root / "Shared"
        scripts.mkdir()
        shared.mkdir()
        src = scripts / "Check.cpp"
        src.write_text('#include "Check.h"\n')
        (scripts / "Check.h").write_text('#if __has_include("../Shared/New.h")\n#include "Use.h"\n#endif\n')
        local = scripts / "Use.h"
        local.write_text("#pragma once\n")
        self.assertNotIn(local, self.discover(src)[1])
        (shared / "New.h").write_text("#pragma once\n")
        events, paths = self.discover(src)
        self.assertNotIn("reused include-scan-Check", events)
        self.assertIn(local, paths)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_registration_watches_absolute_header_neighbours_without_new_include_flags(self):
        scripts = self.root / "Scripts"
        generated = self.root / "Generated"
        scripts.mkdir()
        generated.mkdir()
        src = generated / "Registration.cpp"
        header = scripts / "Widget.h"
        header.write_text('#if __has_include("Ready.h")\n#include "Ready.h"\n#endif\n')
        src.write_text(f'#include "{header.as_posix()}"\n', encoding="utf-8")

        def step():
            return self.discover(src, registration_headers=(scripts,))

        def compile_registration():
            plan = dict(version=1, directory="Scripts", cache="../cache", worker=os.environ["UECLING_TEST_WORKER"])
            job = Build(self.root / "plan.json", plan, None, lambda message: None)
            job.registration_directory = generated
            job.registration_header_roots = (scripts,)
            node = dict(id="Registration", source=str(src), arguments=["-std=c++20"])
            with locked_cache(job.cache):
                return job.compile(node, None, "obj")

        self.assertIn("built include-scan-Registration", step()[0])
        self.assertIn("reused include-scan-Registration", step()[0])
        self.assertEqual(compile_registration(), compile_registration())
        (scripts / "Script.cpp").write_text("int Other;\n")
        second = compile_registration()
        (scripts / "Script.cpp").write_text("int Other = 2;\n")
        self.assertEqual(second, compile_registration())
        local = scripts / "Ready.h"
        local.write_text("#pragma once\n")
        events, paths = step()
        self.assertIn("built include-scan-Registration", events)
        self.assertIn(local, paths)
        self.assertNotEqual(second, compile_registration())
        local.write_text("#error RegistrationMustSeeSibling\n")
        with self.assertRaises(ValueError):
            compile_registration()
        local.unlink()
        self.assertTrue(compile_registration())

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_local_switch_cache_rechecks_macro_and_real_header(self):
        folder = self.root / "Scripts"
        folder.mkdir()
        src, switch = folder / "Use.cpp", folder / "Switch.h"
        a, b = folder / "A.h", folder / "B.h"
        for header in (a, b):
            header.write_text("#pragma once\n")
        switch.write_text('#if PICK\n#include "A.h"\n#else\n#include "B.h"\n#endif\n')

        def run(value, body, expected, which):
            src.write_text(f'#define PICK {value}\n#include "Switch.h"\n#undef PICK\nint x={body};\n')
            report, paths = self.discover(src)
            self.assertIn(which + " include-scan-Use", report)
            self.assertEqual(paths, {src, switch, expected})

        run(1, 1, a, "built")
        run(1, 2, a, "built")  # One-shot mode has no token evidence.
        run(1, 2, a, "reused")
        run(0, 2, b, "built")
        stamp = switch.stat()
        switch.write_text(switch.read_text().replace('"B.h"', '"A.h"'))
        os.utime(switch, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        run(0, 2, a, "built")

    def test_plain_function_expressions_reuse_include_scan(self):
        src = self.root / "test.cpp"
        prefix = '\r\n#include "Types.h"\r\n \r\n#include "Blueprint/UserWidget.h"\r\n'
        for body in ('int f() { return ok() ? 1 : -1; }', 'int f(int n) { return n % 7; }',
                     'void f() { printf("%d", 42); }', r'auto s = "{\"score\":2}";',
                     r'auto s = "a\nb\\c";'):
            src.write_bytes((prefix + body).encode("utf-8-sig"))
            self.assertEqual(plain_prefix(src), prefix)

    def test_scan_prefix_accepts_only_simple_body_guards(self):
        src = self.root / "Preview.cpp"
        prefix = '#include "Preview.h"\n'
        for body in ('#if WITH_EDITORONLY_DATA\n    bIsEditorOnlyActor = true;\n#endif\n',
                     'void Tick() {\n #ifdef PLATFORM_WINDOWS\n#if !WITH_EDITOR\nf();\n'
                     '#elif ENABLE_DEBUG\nh();\n#else\ng();\n#endif\n#endif // windows\n}\n'):
            src.write_bytes((prefix + body).encode())
            last = body.index("\n", body.rindex("#endif")) + 1
            self.assertEqual(plain_prefix(src), prefix + body[:last])
        for body in ('#if WITH_EDITOR\n#include "X.h"\n#endif\n',
                     '#ifdef WITH_EDITOR\n#include M\n#endif\n',
                     '#if __has_include("X.h")\n#endif\n',
                     '#if WITH_EDITOR\n#define M 1\n#endif\n',
                     '#if WITH_EDITOR\n#pragma once\n#endif\n',
                     '#if WITH_EDITOR\n%:include "X.h"\n#endif\n',
                     '#if WITH_EDITOR\n#endif // hi\n#include "Y.h"\n',
                     '#if WITH_EDITOR\n', '#endif\n', '#if A\n#else\n#else\n#endif\n',
                     '#if A\n#else\n#elif B\n#endif\n', '#ifndef X\n#line 42\n#endif\n'):
            src.write_bytes((prefix + body).encode())
            self.assertIsNone(plain_prefix(src), body)

    def test_defined_compiler_guards_keep_the_whole_checked_region(self):
        src = self.root / "Win.cpp"
        front = '#include "Win.h"\n'
        for expression in ('defined(_MSC_VER)', 'defined(__clang__) && !defined(__clang_major__)',
                           '!defined(A)||defined (B)'):
            prefix = front + f'#if {expression}\n#error invalid compiler\n#endif\n'
            src.write_bytes((prefix + 'int Foo() { return 1; }\n').encode())
            self.assertEqual(plain_prefix(src), prefix)
        for unsafe in ('#error text\n', '#if defined(X) && QUERY\n#endif\n',
                       '#if defined(X)\n#include "A.h"\n#endif\n',
                       '#if defined(A)\n#error text \\\ncontinued\n#endif\n'):
            src.write_bytes((front + unsafe).encode())
            self.assertIsNone(plain_prefix(src), unsafe)

    def test_headerless_identity_checks_whole_source_and_extra_search_arguments(self):
        from ResolveUeModules import has_untracked_search
        src = self.root / "Leaf.cpp"
        src.write_bytes(b"int f(){return 1;}\n")
        first = scan_identity(src, None)
        self.assertTrue(first.startswith("source:"))
        src.write_bytes(b"int f(){return 2;}\n")
        self.assertNotEqual(scan_identity(src, None), first)
        for body in (b"import Lib;\n", b"%:include <Header.h>\n", b"??=include <Header.h>\n",
                     b'#include HEADER\n', b'_Pragma("once")\n', b'import "Header.h";\n'):
            src.write_bytes(body)
            self.assertIsNone(scan_identity(src, None), body)
        self.assertFalse(has_untracked_search(dict(arguments=["-std=c++20", "-DNAME=1", "-fms-extensions"],
                                                   include_dirs=["one"], system_include_dirs=["two"])))
        for arg in ("-Iextra", "-isystem", "-imacros", "-include", "-include-pch", "-ivfsoverlay", "/FIfile",
                    "-working-directory", "-fmodule-map-file=m.map", "-Wp,-include,a.h", "@nested.rsp",
                    "-DCHECK=__has_include", "-DJOIN(a,b)=a##b", "-trigraphs"):
            self.assertTrue(has_untracked_search(dict(arguments=[arg])), arg)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_driver_alias_cannot_hide_a_new_header(self):
        (self.root / "Scripts").mkdir()
        extra = self.root / "extra"
        extra.mkdir()
        main = self.root / "Scripts" / "Leaf.cpp"
        main.write_text("#if __has_include(<Extra.h>)\n#include <Extra.h>\n#endif\nint i=0;\n")
        flags = ["--include-directory=" + extra.as_posix()]
        self.assertNotIn("Extra.h", {p.name for p in self.discover(main, flags)[1]})
        (extra / "Extra.h").write_text("#pragma once\n")
        events, paths = self.discover(main, flags)
        self.assertNotIn("reused include-scan-Leaf", events)
        self.assertIn("Extra.h", {p.name for p in paths})

    def test_untracked_query_syntax_does_not_publish_a_scan(self):
        from ResolveUeModules import tracked_queries
        header = self.root / "Gate.h"
        for spelling in (b"__has_\\\ninclude", b"__ha\\ \r\ns_include", b"__ha??/\ns_include",
                         b"__ha##s_include", b"__ha%:%:s_include"):
            header.write_bytes(b'#if ' + spelling + b'("../other/Optional.h")\n#endif\n')
            self.assertFalse(tracked_queries(header, digest(header), False), spelling)
        header.write_bytes(b'#if __has_include("local.h")\n#endif\n')
        self.assertTrue(tracked_queries(header, digest(header), False))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_synthesized_lookup_outside_the_inventory(self):
        folder = self.root / "Scripts"
        folder.mkdir()
        main = folder / "Check.cpp"
        main.write_text('#include "Gate.h"\n')
        (folder / "Gate.h").write_text(
            '#define JOIN(a,b) a##b\n#if JOIN(__ha,s_include)("../extra/Optional.h")\n'
            '#include "Present.h"\n#endif\n')
        (folder / "Present.h").write_text("#pragma once\n")
        self.assertNotIn("Present.h", {p.name for p in self.discover(main)[1]})
        (self.root / "extra").mkdir()
        (self.root / "extra" / "Optional.h").write_text("#pragma once\n")
        events, paths = self.discover(main)
        self.assertNotIn("reused include-scan-Check", events)
        self.assertIn("Present.h", {p.name for p in paths})

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_relative_forced_include_never_disappears_from_validation(self):
        folder = self.root / "Scripts"
        folder.mkdir()
        (folder / "Leaf.cpp").write_text("int f(){return 1;}\n")
        forced = folder / "Force.h"
        forced.write_text('#include "A.h"\n')
        for name in ("A.h", "B.h"):
            (folder / name).write_text("#pragma once\n")
        arguments = []

        def step():
            events, paths = self.discover(folder / "Leaf.cpp", arguments)
            return events, {path.name for path in paths}

        self.assertIn("built include-scan-Leaf", step()[0])
        self.assertIn("reused include-scan-Leaf", step()[0])
        arguments.extend(["-include", "Force.h"])
        self.assertEqual(step()[1], {"Leaf.cpp", "Force.h", "A.h"})
        stamp = forced.stat()
        forced.write_text('#include "B.h"\n')
        os.utime(forced, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        events, names = step()
        self.assertNotIn("reused include-scan-Leaf", events)
        self.assertEqual(names, {"Leaf.cpp", "Force.h", "B.h"})

    def test_interleaved_headers_capture_every_preceding_byte(self):
        src = self.root / "Widget.cpp"
        start = '#include "A.h"\nint n = NEXT;\n'
        for prefix in (start + '  #include <new>\n', start + '#include "Other.h"\r\n',
                       start + '#if CHECK\nint k;\n#endif\n', start + '#if CHECK\n#endif'):
            for tail in ([""] if not prefix.endswith("\n") else ["int a;\n", "// UE module, script\nfloat b;\n"]):
                src.write_bytes((prefix + tail).encode())
                self.assertEqual(plain_prefix(src), prefix)
            src.write_bytes(prefix.replace("NEXT", "1234").encode())
            self.assertNotEqual(plain_prefix(src), prefix)
        for tail in ("#include OTHER\n", '#if CHECK\n#include "X.h"\n#endif\n',
                     'import "X.h";\n', '_Pragma("clang module import X")\n',
                     '__pragma(push_macro("OLD"))\n', 'export module Foo;\n'):
            src.write_bytes((start + tail).encode())
            self.assertIsNone(plain_prefix(src), tail)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_cached_scan_tracks_macro_queries_and_late_includes(self):
        folder = self.root / "Scripts"
        folder.mkdir()
        (folder / "Common.h").write_text('#define CHECK __has_include("A.h")\n#define NEXT __COUNTER__\n')
        (folder / "Select.h").write_text('#if __COUNTER__ == 1\n#include "A.h"\n#else\n#include "B.h"\n#endif\n')
        for name in ("A.h", "B.h"):
            (folder / name).write_text("#pragma once\n")

        def check(body, outcome, *extra):
            (folder / "Use.cpp").write_text('#include "Common.h"\n' + body)
            events, paths = self.discover(folder / "Use.cpp")
            self.assertIn(outcome + " include-scan-Use", events)
            self.assertEqual({p.name for p in paths}, {"Use.cpp", "Common.h", *extra})

        check("int n;\n", "built")
        check("#if CHECK\nint n;\n#endif\n", "built", "A.h")
        check("#if MISSING\nint n;\n#endif\n", "built")
        front = 'int n = NEXT;\n#include "Select.h"\n'
        check(front + "int a;\n", "built", "Select.h", "A.h")
        check(front + "int b;\n", "built", "Select.h", "A.h")
        check(front + "int b;\n", "reused", "Select.h", "A.h")
        check(front.replace("NEXT", "1234") + "int b;\n", "built", "Select.h", "B.h")

    def test_scan_prefix_keeps_comment_bytes_and_all_literal_includes(self):
        src = self.root / "test.cpp"
        prefix = ('// 说明\n#include "X.h" // first\n'
                  '/* multi\nline */\r\n#include <Example/Item.h>\r\n')
        src.write_bytes((prefix + '/* body */ int f() { return 1; }').encode("utf-8-sig"))
        self.assertEqual(plain_prefix(src), prefix)
        src.write_bytes((prefix + 'int x;\n#define PICK 1\n').encode())
        self.assertIsNone(plain_prefix(src))
        src.write_bytes(b'// \xff\n#include "X.h"\n')
        self.assertIsNone(plain_prefix(src))

    def test_generated_method_checksum_is_not_a_header_dependency(self):
        folder = self.root / "UEClingGenerated"
        folder.mkdir()
        src = folder / "ClingMethods_FStats.cpp"

        def identity(digit, owner="A", name="Stats", extra="", path=src):
            stamp = f"// Generated by UECling Script Struct {owner * 32} {digit * 32}\n"
            body = f'#include "Game/{name}.h"\nint FStats::Score() {{ return {digit}; }}\n{extra}'
            path.write_bytes((stamp + body).encode())
            return scan_identity(path, None)

        key = identity("1")
        self.assertTrue(key)
        self.assertEqual(key, identity("2"))
        self.assertNotEqual(key, identity("1", owner="B"))
        self.assertNotEqual(key, identity("1", name="Other"))
        # local15 covers literal late includes and simple guards by keying
        # every byte through the final directive, including the earlier body.
        for late in ('#include "Later.h"\n', "#if OPTION\n#endif\n"):
            with self.subTest(directives=late):
                late_key = identity("1", extra=late)
                self.assertTrue(late_key.endswith(late))
                self.assertNotEqual(late_key, key)
                self.assertNotEqual(late_key, identity("2", extra=late))
        self.assertIsNone(identity("1", extra="#include COMPUTED\n"))
        self.assertIsNone(identity("1", extra='#if __has_include("Optional.h")\n#endif\n'))
        for path in (self.root / src.name, folder / "Game.cpp"):
            self.assertNotEqual(identity("1", path=path), identity("2", path=path))

    def sdk(self, name):
        folder = self.root / name
        folder.mkdir()
        self.target["Modules"][name] = dict(Type="External", Directory=str(folder),
            PublicIncludePaths=[], PublicDependencyModules=[], PublicDefinitions=["SDK_VALUE=42"],
            PublicSystemIncludePaths=[str(folder)])
        return folder

    def test_sdk_match_requires_an_observed_public_header_and_a_declared_external_dependency(self):
        public = self.module("Front")
        sdk = self.sdk("Library")
        self.target["Modules"]["Front"]["PrivateDependencyModules"] = ["Library"]
        header = public / "Front.h"
        private = public.parent / "Private"
        private.mkdir()
        hidden = private / "Private.h"
        hidden.write_text('#include <Nested.h>\n')
        header.write_text('#include "Different.h"\n')
        (sdk / "Nested.h").touch()
        index = self.index()
        with self.assertRaisesRegex(ValueError, "No UE public header"):
            index.owner("Nested.h")
        self.assertIsNone(index.nested_system_module("Nested.h", ["Front"], lambda: [header, hidden]))
        header.write_text('  # include <Nested.h> // SDK\n')
        self.assertEqual(index.nested_system_module("Nested.h", ["Front"], lambda: [header]), "Library")
        self.assertIsNone(index.nested_system_module("../Library/Nested.h", ["Front"], lambda: [header]))
        self.assertIsNone(index.nested_system_module(str(sdk / "Nested.h"), ["Front"], lambda: [header]))
        self.module("Wrapper")
        wrapper = self.target["Modules"]["Wrapper"]
        self.assertIsNone(self.index().nested_system_module("Nested.h", ["Wrapper"], lambda: [header]))
        for field in ("PublicDependencyModules", "PublicIncludePathModules"):
            wrapper[field] = ["Front"]
            self.assertEqual(self.index().nested_system_module("Nested.h", ["Wrapper"], lambda: [header]), "Library")
            self.assertIsNone(self.index().nested_system_module("Nested.h", ["Wrapper"], lambda: []))
            wrapper[field] = []
        self.target["Modules"]["Front"]["PrivateDependencyModules"] = []
        self.assertIsNone(self.index().nested_system_module("Nested.h", ["Front"], lambda: [header]))

    def test_header_only_sdk_requires_a_public_include_and_an_external_module(self):
        front = self.module("Front")
        header = front / "Front.h"
        header.write_text('#include "Contract.h"\n')
        sdk = self.sdk("Interface")
        (sdk / "Contract.h").touch()
        owner = self.target["Modules"]["Front"]
        owner["PrivateIncludePathModules"] = ["Interface"]
        index = self.index()
        self.assertEqual(index.nested_system_module("Contract.h", ["Front"], lambda: [header]), "Interface")
        self.assertIsNone(index.nested_system_module("Contract.h", ["Front"], lambda: []))
        self.assertNotIn("Interface", index.compile_modules(["Front"]))
        with self.assertRaisesRegex(ValueError, "No UE public header"):
            index.owner("Contract.h")
        owner["PrivateDependencyModules"] = ["Interface"]
        self.assertEqual(self.index().nested_system_module("Contract.h", ["Front"], lambda: [header]), "Interface")
        self.target["Modules"]["Interface"]["Type"] = "CPlusPlus"
        self.assertIsNone(self.index().nested_system_module("Contract.h", ["Front"], lambda: [header]))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_nested_sdk_only_expands_header_inputs_and_rechecks_ambiguity(self):
        public = self.module("Front")
        sdk, shadow = self.sdk("Library"), self.sdk("Other")
        self.target["Modules"]["Front"]["PrivateIncludePathModules"] = ["Library"]
        self.target["Modules"]["Front"]["PrivateDependencyModules"] = ["Other"]
        (public / "Front.h").write_text('#pragma once\n#include <Nested.h>\n')
        (sdk / "Nested.h").write_text('#pragma once\nconstexpr int Number = SDK_VALUE;\n')
        dll = self.root / "Binaries/Win64/UnrealEditor-Front.dll"
        lib = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/Front/UnrealEditor-Front.lib"
        for path in (dll, lib):
            path.parent.mkdir(parents=True)
            path.touch()
        self.target["Binaries"].append(dict(Type="DynamicLinkLibrary", File=str(dll), Modules=["Front"]))
        (self.root / "target.json").write_text(json.dumps(self.target))
        (self.root / "uht.json").write_text(json.dumps(self.uht))
        source = self.root / "Use.cpp"
        source.write_text('#include "Front.h"\nstatic_assert(Number == 42);\n')
        plan = self.root / "plan.json"
        plan.write_text(json.dumps(dict(version=1, directory=".", cache="cache",
            worker=os.environ["UECLING_TEST_WORKER"],
            objects=[dict(id="Use", source="Use.cpp", arguments=["-std=c++20"])],
            win64_ue_modules=dict(ubt="target.json", uht="uht.json", header_modules=True))))
        entry = build_plan(plan, None, None, lambda s: None)["ue_modules"]["Use"]
        self.assertEqual(entry["modules"], ["Front"])
        self.assertEqual(entry["header_dependencies"], ["Library"])
        self.assertEqual(entry["libraries"], [str(lib)])
        (shadow / "Nested.h").touch()
        with self.assertRaisesRegex(ValueError, "Ambiguous nested UE system include"):
            build_plan(plan, None, None, lambda s: None)
        source.write_text('#include "Nested.h"\n')
        with self.assertRaisesRegex(ValueError, "No UE public header"):
            build_plan(plan, None, None, lambda s: None)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_nested_public_headers_do_not_add_link_dependencies(self):
        top, view, leaf, shadow = map(self.module, ("Widget", "View", "Leaf", "Shadow"))
        self.target["Modules"]["Widget"]["PrivateDependencyModules"] = ["View", "Shadow"]
        self.target["Modules"]["Leaf"]["PublicDefinitions"] = ["LEAF_NUMBER=42"]
        (top / "Widget.h").write_text('#pragma once\n#include "View.h"\n')
        (view / "View.h").write_text('#pragma once\n#include "Leaf.h"\n')
        (leaf / "Leaf.h").write_text("#pragma once\nconstexpr int N = LEAF_NUMBER;\n")
        dll = self.root / "Binaries/Win64/UnrealEditor-Widget.dll"
        lib = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/Widget/UnrealEditor-Widget.lib"
        for path in (dll, lib):
            path.parent.mkdir(parents=True)
            path.touch()  # Only the entry module has a library. Compile only.
        self.target["Binaries"].append(dict(Type="DynamicLinkLibrary", File=str(dll), Modules=["Widget"]))
        (self.root / "target.json").write_text(json.dumps(self.target))
        (self.root / "uht.json").write_text(json.dumps(self.uht))
        scripts = self.root / "Scripts"
        scripts.mkdir()
        src = scripts / "Use.cpp"
        src.write_text('#include "Widget.h"\nstatic_assert(N == 42);\nint f(){return N;}\n')
        plan = self.root / "plan.json"
        plan.write_text(json.dumps(dict(version=1, directory="Scripts", cache="../cache",
            worker=os.environ["UECLING_TEST_WORKER"],
            objects=[dict(id="Use", source="Use.cpp", arguments=["-std=c++20"])],
            win64_ue_modules=dict(ubt="../target.json", uht="../uht.json", header_modules=True))))
        entry = build_plan(plan, None, None, lambda s: None)["ue_modules"]["Use"]
        self.assertEqual(entry["modules"], ["Widget"])
        self.assertEqual(entry["header_dependencies"], ["View", "Leaf"])
        self.assertEqual(entry["libraries"], [str(lib)])
        self.assertEqual(entry["pcm_candidates"], ["Widget"])
        src.write_text('#include "Widget.h"\nint f(){return N+1;}\n')
        log = []
        build_plan(plan, None, None, log.append)
        self.assertEqual(sum(line.startswith("reused native-map-") for line in log), 3)
        self.assertEqual(entry["pcm_target"], "Win64_Editor")
        self.assertFalse(entry["header_sizes"])  # Explicit profiles keep the original default.
        self.assertNotIn("{ size ", Path(entry["header_module_map"]).read_text())
        cfg = json.loads(plan.read_text())
        cfg["win64_ue_modules"]["header_sizes"] = "false"
        plan.write_text(json.dumps(cfg))
        with self.assertRaisesRegex(ValueError, "header_sizes must be a boolean"):
            build_plan(plan, None, None, log.append)
        cfg["win64_ue_modules"]["header_sizes"] = True
        plan.write_text(json.dumps(cfg))
        lazy = build_plan(plan, None, None, log.append)["ue_modules"]["Use"]
        self.assertTrue(lazy["header_sizes"])
        self.assertEqual(lazy["pcm_candidates"], entry["pcm_candidates"])
        self.assertNotEqual(lazy["header_module_map"], entry["header_module_map"])
        self.assertIn("{ size ", Path(lazy["header_module_map"]).read_text())
        self.assertTrue(list((self.root / "cache/pcm").glob("Win64_Editor-*/**/*.pcm")))
        (shadow / "Leaf.h").write_text("#pragma once\nconstexpr int N = 7;\n")
        with self.assertRaisesRegex(ValueError, "Ambiguous UE include"):
            build_plan(plan, None, None, log.append)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_target_packing_reaches_the_pcm_and_the_consuming_script(self):
        public = self.module("Widget")
        (public / "Widget.h").write_text("#pragma once\nstruct FHeader { char Tag; double Value; };\n"
                                         "constexpr int StorageFlag = _DISABLE_EXTENDED_ALIGNED_STORAGE;\n")
        dll = self.root / "Binaries/Win64/UnrealEditor-Widget.dll"
        lib = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/Widget/UnrealEditor-Widget.lib"
        for path in (dll, lib):
            path.parent.mkdir(parents=True)
            path.touch()  # Only compile the consumer. No DLL is linked here.
        self.target["Binaries"].append(dict(Type="DynamicLinkLibrary", File=str(dll), Modules=["Widget"]))
        (self.root / "target.json").write_text(json.dumps(self.target))
        (self.root / "uht.json").write_text(json.dumps(self.uht))
        source = self.root / "Use.cpp"
        rsp = self.root / "Game.Shared.rsp"
        plan = self.root / "plan.json"
        plan.write_text(json.dumps(dict(version=1, cache="cache", worker=os.environ["UECLING_TEST_WORKER"],
            inputs=[rsp.name], objects=[dict(id="Use", source=source.name, arguments=["-std=c++20"])],
            win64_ue_modules=dict(ubt="target.json", uht="uht.json", header_modules=True))))
        for n in (8, 4):
            rsp.write_text(f"/Zp{n}\n/D_DISABLE_EXTENDED_ALIGNED_STORAGE\n")
            source.write_text('#include "Widget.h"\nstruct FScript { char Tag; double Value; };\n'
                              'static_assert(StorageFlag == 1 && _DISABLE_EXTENDED_ALIGNED_STORAGE == 1);\n'
                              f'static_assert(__builtin_offsetof(FHeader, Value) == {n});\n'
                              f'static_assert(__builtin_offsetof(FScript, Value) == {n});\n')
            log = []
            result = build_plan(plan, None, None, log.append)
            self.assertIn("Widget", result["ue_modules"]["Use"]["pcm_candidates"])
            self.assertIn("built obj-Use", log)
            self.assertTrue(list((self.root / "cache/pcm").rglob("*.pcm")))
            log.clear()
            build_plan(plan, None, None, log.append)
            self.assertIn("reused obj-Use", log)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_auto_pcm_discovery_and_edit(self):
        top, base = map(self.module, ("Widget", "Base"))
        self.target["Modules"]["Widget"]["PublicDependencyModules"] = ["Base"]
        dll = self.root / "Binaries/Win64/UnrealEditor-Widget.dll"
        lib = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/Widget/UnrealEditor-Widget.lib"
        for path in (dll, lib):
            path.parent.mkdir(parents=True)
            path.touch()  # Only compile an OBJ. No mock binary is linked or loaded.
        self.target["Binaries"].append(dict(Type="DynamicLinkLibrary", File=str(dll), Modules=["Widget"]))
        (self.root / "target.json").write_text(json.dumps(self.target))
        (self.root / "uht.json").write_text(json.dumps(self.uht))
        (top / "Widget.h").write_text('#pragma once\n#include "Base.h"\n')
        leaf = base / "Base.h"
        leaf.write_text("#pragma once\nconstexpr int N=1;\n")
        scripts = self.root / "Scripts"
        scripts.mkdir()
        src = scripts / "Lookup.cpp"
        prefix = '#include "Widget.h"\n'
        node = dict(id="Lookup", source="Lookup.cpp", arguments=["-std=c++20"])
        cfg = dict(ubt="../target.json", uht="../uht.json", header_modules=True)
        cfg["header_sizes"] = True
        plan = self.root / "plan.json"
        data = dict(version=1, directory="Scripts", cache="../cache",
                    worker=os.environ["UECLING_TEST_WORKER"], objects=[node], win64_ue_modules=cfg)

        def run():
            plan.write_text(json.dumps(data))
            log = []
            result = build_plan(plan, None, None, log.append)
            self.assertEqual(json.loads(plan.read_text()), data)
            return result["ue_modules"]["Lookup"], log

        for visible in (False, True):
            node["include_dirs"] = [str(top), str(base)] if visible else []
            src.write_text(prefix + 'int f(){return N;}\n')
            found, log = run()
            self.assertEqual(found["modules"], ["Widget"])
            self.assertEqual(found["libraries"], [str(lib)])
            self.assertEqual(found["pcm_candidates"], ["Base", "Widget"])
            self.assertIn("built include-scan-Lookup", log)
            src.write_text(prefix + 'int f(){return N+1;}\n')
            again, log = run()
            self.assertEqual(again, found)
            # No scan service here. An edited body needs preprocessing,
            # but the same module map and its PCMs must survive.
            self.assertIn("built include-scan-Lookup", log)
            self.assertTrue(any(line.startswith("reused native-map-") for line in log))
            self.assertIn("built obj-Lookup", log)
            self.assertIn("reused include-scan-Lookup", run()[1])

        def module_files():
            return {p: (p.stat().st_ino, p.stat().st_mtime_ns) for p in (self.root / "cache/pcm").rglob("*.pcm")}

        initial = module_files()
        self.assertTrue(initial)
        # Changing unrelated export metadata should re-run the probe but
        # preserve the exact module map, compiled object and PCM files.
        old_map = Path(found["header_module_map"])
        stamp = old_map.stat().st_mtime_ns
        (self.root / "target.json").write_text(json.dumps(dict(self.target, ExtraMetadata=1)))
        (self.root / "uht.json").write_text(json.dumps(dict(self.uht, ExtraMetadata=2)))
        updated, log = run()
        self.assertTrue(any(line.startswith("built native-map-") for line in log))
        self.assertEqual(Path(updated["header_module_map"]), old_map)
        self.assertEqual(old_map.stat().st_mtime_ns, stamp)
        self.assertIn("reused obj-Lookup", log)
        self.assertEqual(module_files(), initial)

        # A new guard can hide a file probe in its condition. The one-shot
        # worker only reuses a discovery result for an identical source.
        src.write_text(prefix + 'int f(){\n#if WITH_EDITORONLY_DATA\nreturn N+1;\n#else\nreturn N+2;\n#endif\n}\n')
        _, log = run()
        self.assertIn("built include-scan-Lookup", log)
        self.assertIn("built obj-Lookup", log)
        src.write_text(src.read_text() + "int extra(){ return 3; }\n")
        _, log = run()
        self.assertIn("built include-scan-Lookup", log)
        self.assertIn("reused include-scan-Lookup", run()[1])
        self.assertIn("built obj-Lookup", log)
        self.assertEqual(module_files(), initial)

        (scripts / "NewHelper.h").write_text("#pragma once\nconstexpr int Extra = 3;\n")
        src.write_text(prefix + '#include "NewHelper.h"\nint f(){return N+Extra;}\n')
        _, log = run()
        self.assertIn("built include-scan-Lookup", log)
        self.assertIn("built obj-Lookup", log)
        self.assertTrue(any(line.startswith("reused native-map-") for line in log))
        self.assertEqual(module_files(), initial)

        before = leaf.stat()
        leaf.write_text("#pragma once\nconstexpr int N=2;\n")
        os.utime(leaf, ns=(before.st_atime_ns, before.st_mtime_ns))
        _, log = run()
        self.assertNotEqual(module_files(), initial)
        self.assertIn("built include-scan-Lookup", log)
        self.assertTrue(any(line.startswith("built native-map-") for line in log))
        self.assertIn("built obj-Lookup", log)
        (scripts / "Widget.h").write_text("#pragma once\nconstexpr int N=3;\n")
        found, log = run()
        self.assertEqual(found["modules"], [])
        self.assertNotIn("header_module_map", found)
        self.assertIn("built include-scan-Lookup", log)
        src.write_text('#if 0\n#include "Absent.h"\n#endif\nint f(){return 5;}\n')
        found, log = run()
        self.assertEqual(found["modules"], [])
        self.assertFalse(any("include-scan-" in line for line in log))
