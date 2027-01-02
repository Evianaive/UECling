"""Protocol, producer isolation and failure behavior of optional SBP PCMs."""
from pathlib import Path
from threading import Event
from types import SimpleNamespace
import copy
import json
import os
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ScriptPcm as imports
from BuildIncremental import Build, digest


class ScriptPcmTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.project = self.root / "Game.uproject"
        self.project.touch()
        self.session = self.root / "Saved/NativeEditor/service"
        self.session.mkdir(parents=True)
        self.pool = imports.Pool(self.project, self.session)
        self.addCleanup(self.pool.executor.shutdown)
        self.plan = dict(worker=str(self.root / "Worker.exe"), target_inputs={},
                         win64_ue_modules=dict(ubt="", uht=""))
        self.module = self.root / "Source/Panel"
        self.index = SimpleNamespace(modules={"Panel": dict(Directory=str(self.module))})
        self.header = self.module / "Public/Test.h"
        self.header.parent.mkdir(parents=True)
        self.header.write_text("#pragma once\nint Value();\n")
        self.headers = {"Test.h": ("Panel", self.header)}
        self.request = dict(bases=[], includes='#include "Test.h"', script_directory=str(self.root / "Scripts"))
        self.lib = self.root / "UnrealEditor-Panel.lib"
        self.lib.touch()
        self.core = self.root / "UECore-hash.pcm"
        self.core.write_bytes(b"Core")
        self.base = dict(identity="base", script_modules=["Panel"], libraries=[str(self.lib)],
                         arguments=["-I", str(self.header.parent), "-fno-implicit-module-maps",
                                    "-fno-implicit-modules", "-fmodule-file=UECore=" + str(self.core)],
                         pcm=[str(self.core)])
        self.log = []

    def test_cached_roots_preserve_order_and_never_share_a_mutable_result(self):
        a, b = self.root / "A", self.root / "B"
        args = ["-I", str(a), "-isystem", str(b), "-iquote", str(a)]
        roots = imports._roots(args)
        self.assertEqual(roots, [a, b])
        roots.clear()
        self.assertEqual(imports._roots(args), [a, b])
        args[1], args[3] = args[3], args[1]
        self.assertEqual(imports._roots(args), [b, a])

    def test_supplemental_header_group_rechecks_bytes_and_controls(self):
        self.plan["win64_usn_cache"] = True
        folder = self.pool.cache / "supplement"
        headers = [self.header.parent / f"Header{i}.h" for i in range(96)]
        for p in headers:
            p.write_bytes(b"int a;")
        inputs = {str(p): digest(p) for p in [*headers, self.core]}
        record = dict(generation="a" * 32, inputs=inputs)

        def check(**hashes):
            build = imports._build(self.project, self.pool.cache, self.plan)
            build.hashes.update(hashes)
            return self.pool._verified_inputs(folder, self.plan, build, record, self.log.append)

        self.assertTrue(check())
        proof = self.pool.header_proof[1].result(timeout=10)
        self.assertTrue(check())
        self.assertEqual("SBP headers verified as a group=96" in self.log, proof is not None)
        # A prior observation in this request always wins over a cached hash.
        self.assertFalse(check(**{str(headers[1]): "0" * 64}))
        self.core.write_bytes(b"V002")
        self.assertFalse(check())
        self.core.write_bytes(b"Core")
        self.assertTrue(check())
        p = headers[0]
        stamp = p.stat()
        p.write_bytes(b"int b;")
        os.utime(p, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        self.assertFalse(check())
        p.write_bytes(b"int a;")
        self.assertTrue(check())
        self.pool.header_proof[1].result(timeout=10)
        replacement = self.root / "new.h"
        replacement.write_bytes(b"int c;")
        os.replace(replacement, p)
        self.assertFalse(check())
        # Without a journal the ordinary check still detects changed bytes.
        with patch("NativeSearch.volume_delta", side_effect=OSError):
            p.write_bytes(b"int a;")
            self.assertTrue(check())
            self.pool.header_proof[1].result(timeout=10)
            p.write_bytes(b"int d;")
            self.assertFalse(check())

    def test_supplemental_header_group_does_not_block_or_cross_generations(self):
        from concurrent.futures import Future
        self.plan["win64_usn_cache"] = True
        folder = self.pool.cache / "supplement"
        inputs = {}
        for i in range(96):
            p = self.header.parent / f"Test{i}.h"
            p.touch()
            inputs[str(p)] = digest(p)
        record = dict(generation="a" * 32, inputs=inputs)

        def check():
            build = imports._build(self.project, self.pool.cache, self.plan)
            return self.pool._verified_inputs(folder, self.plan, build, record, self.log.append)

        pending = Future()
        with patch.object(self.pool.executor, "submit", return_value=pending) as submit:
            self.assertTrue(check())
            with patch.object(pending, "result", side_effect=AssertionError("must not wait")) as result:
                self.assertTrue(check())
                result.assert_not_called()
            submit.assert_called_once()
        record["generation"] = "b" * 32
        with patch.object(self.pool.executor, "submit", side_effect=RuntimeError):
            self.assertTrue(check())
            self.assertTrue(pending.cancelled())
            self.assertIsNone(self.pool.header_proof)
            p.write_bytes(b"int d;")
            self.assertFalse(check())

    def request_pcm(self, request=None, base=None):
        return self.pool.apply(base or self.base, request or self.request, self.headers, self.index,
                               self.plan, None, self.log.append)

    def finish(self, response):
        job = response["script_pcm_job"]
        next(f for j, f in self.pool.jobs.values() if j == job).result(timeout=15)
        return json.loads((self.session / (job + ".imports.result.json")).read_bytes())

    def stub_worker(self):
        # Keep the real producer, guards, journal, publication and pin handling.
        # Only replace the external Clang processes.
        def compile_only(build, out, step, args):
            if (out / "Containers.h").is_file():
                if step == "produce":
                    self.assertNotIn("-fno-implicit-modules", args)
                    self.assertTrue(any(a.startswith("-fmodule-file=UESBPPanel=") for a in args))
                    seed = (out / "Containers.h").read_text()
                    self.assertTrue(seed.startswith("#pragma clang module import UECore\n"))
                    self.assertNotIn("Test.h", seed)
                    self.assertIn('#include "Test.h"', (out / "Use.cpp").read_text())
                    pcm = out / "pcm/ctx/UESBPContainerTemplates-f.pcm"
                    pcm.parent.mkdir(parents=True)
                    pcm.write_bytes(b"template")
                elif step == "verify":
                    self.assertIn("-fno-implicit-modules", args)
                    self.assertTrue(any(a.startswith("-fmodule-file=UESBPContainerTemplates=") for a in args))
                    return "remark: importing module 'UESBPContainerTemplates'"
                return ""
            if step == "text":
                self.assertIn("-fno-implicit-modules", args)
                (out / "text.macros").write_text("#define PANEL_VISIBLE 1\n")
                self.assertIn("-MV", args)
                (out / "text.d").write_text(f'UEClingDependencies: "{self.header}"\n', encoding="utf-8")
                self.assertIn("-fshow-skipped-includes", args)
                return f". {self.header}\n"
            if step == "produce":
                self.assertNotIn("-fno-implicit-modules", args)
                self.assertIn("-fmodule-file=UECore=" + str(self.core), args)
                pcm = out / "pcm/ctx/UESBPPanel-f.pcm"
                pcm.parent.mkdir(parents=True)
                pcm.write_bytes(b"Panel")
            if step == "verify":
                self.assertIn("-fno-implicit-modules", args)
                self.assertTrue(any(a.startswith("-fmodule-file=UESBPPanel=") for a in args))
                self.assertIn("#ifndef PANEL_VISIBLE", (out / "Use.cpp").read_text())
                return "remark: importing module 'UESBPPanel'"
            return ""
        def companion(build, out, args, header):
            obj = out / "Containers.obj"
            obj.write_bytes(b"container implementation")
            return obj
        self.enterContext(patch.object(imports, "_container_object", side_effect=companion))
        self.enterContext(patch.object(imports, "_compile", side_effect=compile_only))
        self.enterContext(patch.object(Build, "module_inputs", return_value={self.header}))

    def test_container_hints_never_replay_script_code(self):
        simple = "TMap<FIntPoint,TArray<int32>>"
        text = imports._template_header([simple, "TSet<FName>"])
        self.assertIn("FindOrAdd(K).Add(V)", text)
        self.assertIn("S.Contains(K)", text)
        for as_obj in (False, True):
            self.assertNotIn(" Local;", imports._template_header([simple], companion=as_obj))
            usage = imports._template_header([simple, simple], lifetime=True, companion=as_obj)
            self.assertEqual(usage.count("::" + simple + " Local; (void)Local;"), 1)
            self.assertEqual(imports._template_header(["TMap<int32,int32>", "TSet<FName>"], companion=as_obj),
                             imports._template_header(["TMap<int32,int32>", "TSet<FName>"],
                                                      companion=as_obj, lifetime=True))
            self.assertEqual(imports._template_header(["TMap<int32,TArray<NotApproved>>"],
                                                      companion=as_obj, lifetime=True), "")
        companion = imports._template_header([simple, "TSet<FName>"], companion=True)
        self.assertIn("::FindOrAdd);", companion)
        self.assertIn("::Add);", companion)
        self.assertIn("::Contains;", companion)
        self.assertIn("static __attribute__((used)) void Anchor(", companion)
        self.assertNotIn("void Use(", companion)
        for keyword in ("bool", "double", "float"):
            scalar = imports._template_header(["TMap<int32," + keyword + ">"], companion=True)
            self.assertIn("static_cast<" + keyword + "&", scalar)
            self.assertNotIn("::" + keyword, scalar)
        self.assertEqual(imports._template_header(["TSet<FName>", simple, simple]), text)
        for invalid in (["TMap<FScriptPoint,TArray<int32>>"], ["TSet<UObject*>"],
                        ["TMap<FIntPoint,FOverlay>"], ["TMap<int32,int32>; void foo(){}"],
                        [simple + "\n#error X"], [simple] * 9, [None], "TSet<FName>", []):
            self.assertEqual(imports._template_header(invalid), "")

    def test_seed_can_finish_before_second_edit_without_publishing_unchecked_inputs(self):
        self.stub_worker()
        request = dict(self.request, warm_container_lifetime=True,
                       containers=["TMap<FIntPoint,TArray<int32>>"])
        first = self.request_pcm(request)
        self.assertEqual((first["script_pcm"], first["template_pcm"]), ("queued", "queued"))
        self.assertNotEqual(first["script_pcm_job"], first["template_job"])
        self.assertEqual(first["pcm"], self.base["pcm"])
        self.assertTrue(self.finish(first)["ok"])
        ready = self.finish(dict(script_pcm_job=first["template_job"]))
        self.assertTrue(ready["ok"], ready)
        hot = self.request_pcm(request)
        self.assertEqual((hot["script_pcm"], hot["template_pcm"]), ("hit", "hit"))
        self.assertEqual(len(hot["pcm"]), len(self.base["pcm"]) + 2)
        self.assertEqual(Path(hot["libraries"][-1]).name, "Containers.obj")
        self.assertEqual(self.request_pcm(dict(request, rejected=[hot["identity"]]))["pcm"], hot["pcm"][:-1])
        Path(hot["libraries"][-1]).write_bytes(b"changed")
        broken = self.request_pcm(request)
        self.assertEqual(broken["pcm"], hot["pcm"][:-1])
        self.assertEqual(broken["template_pcm"], "queued")
        self.assertTrue(self.finish(dict(script_pcm_job=broken["template_job"]))["ok"])

    def test_seed_in_progress_never_blocks_validated_modules_or_queues_duplicates(self):
        self.stub_worker()
        request = dict(self.request, warm_container_lifetime=True, containers=["TSet<FName>"])
        entered, resume = Event(), Event()
        produce = imports._produce_templates

        def hold(*args):
            entered.set()
            if not resume.wait(10):
                raise AssertionError("Template job blocked request thread")
            produce(*args)

        with patch.object(imports, "_produce_templates", side_effect=hold) as wrapped:
            first = self.request_pcm(request)
            try:
                self.assertTrue(self.finish(first)["ok"])
                self.assertTrue(entered.wait(5))
                pending = self.request_pcm(request)
                self.assertEqual((pending["script_pcm"], pending["template_pcm"]), ("hit", "pending"))
                self.assertEqual(pending["template_job"], first["template_job"])
                self.assertEqual(len(pending["pcm"]), len(self.base["pcm"]) + 1)
                other = self.request_pcm(dict(request, containers=["TSet<int32>"]))
                self.assertNotEqual(other["template_job"], first["template_job"])
                self.assertEqual(other["template_pcm"], "queued")
            finally:
                resume.set()
            for item in (first, other):
                result = self.finish(dict(script_pcm_job=item["template_job"]))
                self.assertTrue(result["ok"], result)
            self.assertEqual(wrapped.call_count, 2)
        self.assertEqual(self.request_pcm(request)["template_pcm"], "hit")

    def test_failed_seed_keeps_valid_imports_and_failed_imports_never_seed(self):
        self.stub_worker()
        req = dict(self.request, warm_container_lifetime=True, containers=["TSet<FName>"])
        with patch.object(imports, "_produce_templates", side_effect=ValueError("bad seed")) as produce:
            first = self.request_pcm(req)
            self.assertTrue(self.finish(first)["ok"])
            self.assertFalse(self.finish(dict(script_pcm_job=first["template_job"]))["ok"])
            hit = self.request_pcm(req)
            self.assertEqual((hit["script_pcm"], hit["template_pcm"]), ("hit", "cooldown"))
            with patch.object(imports, "_produce", side_effect=ValueError("bad imports")):
                modified = self.request_pcm(req, dict(self.base, identity="other"))
                self.assertFalse(self.finish(modified)["ok"])
                self.assertFalse(self.finish(dict(script_pcm_job=modified["template_job"]))["ok"])
            produce.assert_called_once()

    def test_cold_without_opt_in_remains_on_demand(self):
        self.stub_worker()
        first = self.request_pcm(dict(self.request, containers=["TSet<FName>"]))
        self.assertNotIn("template_job", first)
        self.assertTrue(self.finish(first)["ok"])
        for bad in (dict(adopted=True), dict(generated_arguments=[".."]), dict(containers=["TSet<UObject*>"])):
            request = dict(self.request, warm_container_lifetime=True, containers=["TSet<FName>"])
            request.update(bad)
            self.assertIsNone(imports._template_seed(request))

    def test_template_overlay_restarts_and_rejects_changed_or_corrupt_inputs(self):
        self.stub_worker()
        self.assertTrue(self.finish(self.request_pcm())["ok"])
        base = self.request_pcm()
        request = dict(self.request, containers=["TMap<FIntPoint,TArray<int32>>"])
        queued = self.request_pcm(request)
        self.assertEqual((queued["script_pcm"], queued["template_pcm"]), ("hit", "queued"))
        self.assertEqual(queued["pcm"], base["pcm"])
        result = self.finish(dict(script_pcm_job=queued["template_job"]))
        self.assertTrue(result["ok"], result)
        hot = self.request_pcm(request)
        self.assertEqual(hot["template_pcm"], "hit", self.log)
        self.assertEqual(hot["pcm"][:-1], base["pcm"])
        self.assertEqual(hot["libraries"][:-1], base["libraries"])
        self.assertEqual(Path(hot["libraries"][-1]).name, "Containers.obj")
        self.assertIn("-DUECLING_SBP_CONTAINER_PCM=1", hot["arguments"])
        self.assertEqual(self.request_pcm(dict(request, rejected=[hot["identity"]]))["pcm"], base["pcm"])
        other = imports.Pool(self.project, self.session)
        self.addCleanup(other.close)
        restarted = other.apply(self.base, request, self.headers, self.index, self.plan, None, self.log.append)
        self.assertEqual(restarted["identity"], hot["identity"])
        Path(hot["pcm"][-1]).write_bytes(b"corrupt seed")
        miss = self.request_pcm(request)
        self.assertEqual(miss["pcm"], base["pcm"])
        self.assertEqual(miss["template_pcm"], "queued")
        self.assertTrue(self.finish(dict(script_pcm_job=miss["template_job"]))["ok"])
        repaired = self.request_pcm(request)
        self.assertNotEqual(repaired["identity"], hot["identity"])
        Path(repaired["libraries"][-1]).write_bytes(b"truncated companion")
        missing = self.request_pcm(request)
        self.assertEqual(missing["libraries"], base["libraries"])
        self.assertEqual(missing["template_pcm"], "queued")
        self.assertTrue(self.finish(dict(script_pcm_job=missing["template_job"]))["ok"])
        self.header.write_text("#pragma once\nint NewValue();\n")
        stale = self.request_pcm(request)
        self.assertNotIn("template_pcm", stale)
        self.assertEqual(stale["script_pcm"], "queued")
        self.finish(stale)

    def test_bad_template_never_drops_the_imports(self):
        self.stub_worker()
        self.assertTrue(self.finish(self.request_pcm())["ok"])
        base = self.request_pcm()
        request = dict(self.request, containers=["TSet<FName>"])
        with patch.object(imports, "_produce_templates", side_effect=ValueError("unsupported type")):
            queued = self.request_pcm(request)
            result = self.finish(dict(script_pcm_job=queued["template_job"]))
            self.assertFalse(result["ok"])
        after = self.request_pcm(request)
        self.assertEqual(after["template_pcm"], "cooldown")
        self.assertEqual(after["pcm"], base["pcm"])
        self.assertEqual(after["script_pcm"], "hit")

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER to the Win64 Worker")
    def test_worker_tracks_header_under_a_system_path_with_spaces(self):
        sdk = self.root / "Program Files (x86)" / "Test SDK"
        (sdk / "UObject").mkdir(parents=True)
        (sdk / "CoreMinimal.h").write_text("#pragma once\n")
        (sdk / "UObject/Object.h").write_text("#pragma once\n")
        system = sdk / "Tools.h"
        system.write_text("#pragma once\nstruct Tool {};\n")
        self.header.write_text("#pragma once\n#include <Tools.h>\nTool Value();\n")
        self.plan["worker"] = os.environ["UECLING_TEST_WORKER"]
        base = dict(self.base, pcm=[], arguments=[
            "--no-default-config", "-nostdinc", "-std=c++20", "-fmodules", "-fno-implicit-modules",
            "-fno-implicit-module-maps", "-I", str(self.header.parent), "-isystem", str(sdk)])
        first = self.request_pcm(base=base)
        self.assertEqual(first["script_pcm"], "queued")
        result = self.finish(first)
        self.assertTrue(result["ok"], result)
        self.assertEqual(self.request_pcm(base=base)["script_pcm"], "hit", self.log)
        record = json.loads(next(self.pool.cache.glob("*/current.json")).read_bytes())
        self.assertIn(str(system), record["inputs"])

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER to the Win64 Worker")
    def test_worker_split_module_needs_the_earlier_import(self):
        # The supplemental header uses a type made visible by the preceding
        # include. It must not gain access to that type in the reverse order.
        self.plan["worker"] = os.environ["UECLING_TEST_WORKER"]
        public = self.header.parent
        (public / "UObject").mkdir()
        (public / "UObject/Object.h").touch()
        (public / "CoreMinimal.h").touch()
        direct = public / "Base.h"
        direct.write_text("#pragma once\nstruct FBase { int Count; };\n")
        self.header.write_text("#pragma once\ninline int Value(FBase Base) { return Base.Count; }\n")
        self.headers[direct.name] = "Panel", direct
        folder = self.root / "pcm/target"
        generation = folder / ("e" * 32)
        generation.mkdir(parents=True)
        module_map = self.root / "module.modulemap"
        module_map.write_text('module UEPanel {\n  header "' + direct.as_posix() + '"\n  export *\n}\n')
        unit = self.root / "Base.cpp"
        unit.write_text('#include "Base.h"\n')
        args = ["--no-default-config", "-nostdinc", "-std=c++20", "-fmodules",
                "-fno-implicit-module-maps", "-I", str(public), "-fmodule-map-file=" + module_map.as_posix()]
        build = imports._build(self.project, folder, self.plan)
        imports._compile(build, folder, "base", [*args, "-fmodules-cache-path=" + generation.as_posix(),
                                                  "-fsyntax-only", unit.as_posix()])
        pin, = generation.rglob("*.pcm")
        saved = pin.read_bytes()
        manifest = dict(generation=generation.name, inputs=build.snapshot({module_map, direct, pin}))
        (folder / "current.json").write_text(json.dumps(manifest))
        base = dict(self.base, pcm=[str(pin)], arguments=imports.readonly_module_args(args, [str(pin)]))
        request = dict(self.request, includes='#include "Base.h"\n#include "Test.h"')
        result = self.finish(self.request_pcm(request, base))
        self.assertTrue(result["ok"], result)
        self.assertEqual(self.request_pcm(request, base)["script_pcm"], "hit")
        record = json.loads(next(self.pool.cache.glob("*/current.json")).read_bytes())
        prelude, = (Path(p) for p in record["inputs"] if p.endswith(".imports.h"))
        self.assertEqual(prelude.read_text(), "#pragma clang module import UEPanel\n")
        reverse = dict(self.request, includes='#include "Test.h"\n#include "Base.h"')
        failed = self.finish(self.request_pcm(reverse, base))
        self.assertFalse(failed["ok"])
        self.assertIn("FBase", failed["error"])
        self.assertEqual(self.request_pcm(reverse, base)["script_pcm"], "cooldown")
        self.assertEqual(self.request_pcm(request, base)["script_pcm"], "hit")
        self.assertEqual(pin.read_bytes(), saved)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER to the Win64 Worker")
    def test_worker_cycle_one_pcm_two_libraries_and_reopen(self):
        self.plan["worker"] = os.environ["UECLING_TEST_WORKER"]
        public = self.header.parent
        (public / "UObject").mkdir()
        (public / "UObject/Object.h").write_text("#pragma once\n")
        (public / "CoreMinimal.h").write_text("#pragma once\n")
        peer = self.root / "Source/Peer/Public/Peer.h"
        peer.parent.mkdir(parents=True)
        peer.write_text('#pragma once\n#include "Test.h"\nstruct FPeer { int X; };\n')
        self.header.write_text('#pragma once\n#include "Peer.h"\nstruct FPanel { int Y; };\n')
        self.headers["Peer.h"] = ("Peer", peer)
        self.index.modules["Peer"] = {"Directory": str(peer.parent.parent)}
        lib = self.root / "UnrealEditor-Peer.lib"
        lib.touch()
        request = dict(self.request, includes='#include "Test.h"\n#include "Peer.h"')
        args = ["--no-default-config", "-nostdinc", "-std=c++20", "-fmodules",
                "-fno-implicit-module-maps", "-fno-implicit-modules", "-I", str(public), "-I", str(peer.parent)]
        base = dict(self.base, arguments=args, pcm=[], libraries=[str(self.lib), str(lib)],
                    script_modules=["Panel", "Peer"])
        queued = self.request_pcm(request, base)
        self.assertEqual(queued["script_pcm"], "queued")
        result = self.finish(queued)
        self.assertTrue(result["ok"], result)
        hit = self.request_pcm(request, base)
        self.assertEqual(hit["script_pcm"], "hit", self.log)
        pcm, = hit["pcm"]
        self.assertTrue(Path(pcm).name.startswith("UESBPGroup_"))
        folder, = self.pool.cache.glob("*/current.json")
        record = json.loads(folder.read_bytes())
        self.assertEqual(record["groups"], [["SBPPanel", "SBPPeer"]])
        graph = json.loads((folder.parent / record["generation"] / "graph.json").read_bytes())
        self.assertEqual(len(graph["edges"]), 2)
        self.assertEqual(graph["cycles"], record["groups"])
        names = ["UESBPPanel", "UESBPPeer"]
        with self.assertRaisesRegex(ValueError, "Missing Editor import library for Peer"):
            imports._bind(dict(base, libraries=[str(self.lib)]), folder.parent, names, record)
        with self.assertRaises(ValueError):
            imports._bind(base, folder.parent, names, dict(record, groups=[["SBPPanel"]]))
        pool = imports.Pool(self.project, self.session)
        self.addCleanup(pool.executor.shutdown)
        reopened = pool.apply(base, request, self.headers, self.index, self.plan, None, self.log.append)
        self.assertEqual(reopened["identity"], hit["identity"])
        self.assertEqual(reopened["script_pcm"], "hit")
        self.assertFalse(pool.jobs)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER to the Win64 Worker")
    def test_later_sibling_template_use_emits_definitions_in_the_consumer(self):
        # C++20 local visibility used to leave an undefined inline in the
        # consumer if First.h preceded Test.h and Test.h imported Registry.
        # Check machine-code input, not just successful PCM publication.
        self.plan["worker"] = os.environ["UECLING_TEST_WORKER"]
        public = self.header.parent
        (public / "UObject").mkdir()
        (public / "UObject/Object.h").write_text("#pragma once\n")
        (public / "CoreMinimal.h").write_text("#pragma once\n")
        first = public / "First.h"
        first.write_text("#pragma once\nstruct First {};\n")
        self.headers[first.name] = "Panel", first
        self.header.write_text(
            '#pragma once\n#include "Styles.h"\n'
            'struct Button { const Style* S; Button() : S(&registry().getStyle<Style>(1)) {} };\n')
        args = ["--no-default-config", "-nostdinc", "-std=c++20", "-fno-delayed-template-parsing",
                "-fmodules", "-fcxx-modules", "-fno-implicit-module-maps", "-fno-implicit-modules",
                "-I", str(public)]
        libraries = [str(self.lib)]
        for module, code in [
            ("Types", "struct Style { int Tint; };\n"),
            ("Styles", '#include "Types.h"\nstruct Registry {\n'
                       '  template<class T> const T& getStyle(int, const T* v, bool) const {\n'
                       '    static T value{}; return v ? *v : value;\n  }\n'
                       '  template<class T> const T& getStyle(int i, const T* v = nullptr) const {\n'
                       '    return getStyle<T>(i, v, !v);\n  }\n};\nconst Registry& registry();\n')]:
            path = self.root / "Source" / module / "Public" / (module + ".h")
            path.parent.mkdir(parents=True)
            path.write_text("#pragma once\n" + code)
            self.headers[path.name] = module, path
            self.index.modules[module] = {"Directory": str(path.parent.parent)}
            lib = self.root / ("UnrealEditor-" + module + ".lib")
            lib.touch()
            libraries.append(str(lib))
            args.extend(["-I", str(path.parent)])
        base = dict(self.base, arguments=args, pcm=[], libraries=libraries, script_modules=list(self.index.modules))
        prefix = ''.join(f'#include "{name}.h"\n' for name in ("Types", "Styles", "First", "Test"))
        request = dict(self.request, includes=prefix)
        result = self.finish(self.request_pcm(request, base))
        self.assertTrue(result["ok"], result)
        pinned = self.request_pcm(request, base)
        self.assertEqual(pinned["script_pcm"], "hit", self.log)
        self.assertEqual(len(pinned["pcm"]), 3)
        source, ir = self.root / "Consumer.cpp", self.root / "Consumer.ll"
        source.write_text(prefix + "const Style* makeButton() { return Button().S; }\n")
        build = imports._build(self.project, self.pool.cache, self.plan)
        imports._compile(build, self.root, "ir", [*pinned["arguments"], "-S", "-emit-llvm",
                                                  "-Werror=undefined-inline", "-o", str(ir), str(source)])
        lines = [s for s in ir.read_text(encoding="utf-8").splitlines() if "getStyle" in s]
        self.assertEqual(sum(s.startswith("define ") for s in lines), 2, lines)
        self.assertFalse(any(s.startswith("declare ") for s in lines), lines)

    def test_probe_ignores_blank_lines_but_preserves_order_and_duplicates(self):
        def probe(text):
            return imports._surface(dict(self.request, includes=text), self.headers,
                                    self.index, self.base["arguments"])
        a, b = '#include "Test.h"', '#include "Base.h"'
        regular = probe(a + "\n" + b)
        self.assertIsNotNone(regular)
        self.assertEqual(regular, probe(a + "\r\n\r\n   \r\n// Blank\n" + b))
        self.assertNotEqual(regular, probe(b + "\n" + a))
        self.assertNotEqual(regular, probe(a + "\n" + a + "\n" + b))
        self.assertNotEqual(regular, probe("#include <Test.h>\n" + b))

    def test_non_literal_and_non_public_includes_remain_textual(self):
        for include in ('#if IS_TEST\n#include "Test.h"\n#endif', '#define X 1\n#include "Test.h"',
                        '#include HEADER', '#include "Other.h"', '// #include "Test.h"'):
            self.assertIs(self.base, self.request_pcm(dict(self.request, includes=include)))
        self.assertIs(self.base, self.request_pcm(dict(self.request, warm=False)))
        self.headers["Test.h"] = "Panel", self.module / "Private/Test.h"
        self.assertIs(self.base, self.request_pcm())
        self.assertFalse(self.pool.jobs)

    def test_already_present_native_pcm_is_not_remapped(self):
        base = copy.deepcopy(self.base)
        base["arguments"].append("-fmodule-file=UEPanel=existing.pcm")
        self.assertIs(base, self.request_pcm(base=base))
        self.assertFalse(self.pool.jobs)

    def partial_base(self):
        folder = self.root / "pcm/target"
        generation = "f" * 32
        pin = folder / generation / "context/UEPanel-HASH.pcm"
        pin.parent.mkdir(parents=True)
        pin.write_bytes(b"UEPanel")
        module_map = self.root / "module.modulemap"
        direct = self.header.with_name("Base.h")
        transit = self.header.with_name("InternalDependency.h")
        for path in (direct, transit):
            path.write_text("#pragma once\n")
            self.headers[path.name] = "Panel", path
        module_map.write_text('module UEPanel {\n  header "' + direct.as_posix() + '"\n}\n')
        # The map owns Base.h. Only the indirect include is present in the
        # input union. Neither can be claimed by a supplemental module.
        inputs = {str(p): {} for p in (pin, module_map, transit)}
        manifest = folder / "current.json"
        manifest.write_text(json.dumps(dict(generation=generation, inputs=inputs)))
        args = [*self.base["arguments"][:-1], "-fmodule-map-file=" + module_map.as_posix(),
                "-fmodule-file=UEPanel=" + str(pin)]
        base = dict(self.base, pcm=[str(pin)], arguments=args)
        request = dict(self.request, includes='\n'.join(f'#include "{name}"' for name in self.headers))
        return base, request, manifest

    def test_extend_only_uncovered_public_headers_in_pinned_module(self):
        base, request, manifest = self.partial_base()
        before = copy.deepcopy(base)
        index = manifest.read_bytes()
        names, entries, prefix = imports._surface(request, self.headers, self.index, base["arguments"])
        self.assertEqual(names, ["UESBPPanel"])
        self.assertEqual(entries, {"SBPPanel": [self.header.as_posix()]})
        self.assertIn(request["includes"], prefix)
        with patch.object(Path, "read_bytes", side_effect=AssertionError("reread base index")):
            self.assertEqual(imports._surface(request, self.headers, self.index, base["arguments"])[1], entries)
        self.assertIsNone(imports._surface(dict(request, includes='#include "InternalDependency.h"'),
                                          self.headers, self.index, base["arguments"]))
        self.assertEqual(base, before)
        self.assertEqual(index, manifest.read_bytes())

    def test_only_replay_visible_matching_pin_before_first_supplemental_header(self):
        pins = {"UEPanel": "base dir/UEPanel.pcm", "UEOther": "UEOther.pcm"}
        entries = {"SBPPanel": ["Public/Extra.h", "Public/More.h"]}
        direct = "Parent.h:4:2: remark: importing module 'UEPanel' from 'base dir/UEPanel.pcm' [-Rmodule-import]\n"
        first, second = ".. Public//Extra.h\n", ". Public/More.h\n"
        def prior(trace):
            return imports._prior_imports(imports._visible_pins(entries, pins, trace), {})
        self.assertEqual(prior(direct + first), {"SBPPanel": ["UEPanel"]})
        for log in (direct, first + direct + second, direct.replace("base dir", "old") + first,
                    direct.replace(" from", " into 'UEOther' from") + first,
                    direct.replace("UEPanel", "UEOther").replace("base dir/", "") + first):
            with self.subTest(log=log):
                self.assertEqual(prior(log), {})

    def test_only_move_late_pins_over_proven_duplicate_text_in_the_same_tree(self):
        pins = {"UEBase": "project/UEBase.pcm"}
        entries = {"SBPEditor": ["Editor.h"], "SBPOther": ["Other.h"]}
        text = ". Editor.h\n.. EngineTypes.h\n... Leaf.h\n.. EditorEngine.h\n"
        remark = "EditorEngine.h:9:2: remark: importing module 'UEBase' from 'project/UEBase.pcm' [-Rmodule-import]\n"
        def replay(log, provider="EngineTypes.h"):
            late = {}
            imports._visible_pins(entries, pins, log, late=late)
            return imports._overlapping_pins(late, {"UEBase": {Path(provider)}})
        self.assertEqual(replay(text + remark), {"SBPEditor": {"UEBase": Path(os.path.normcase("EngineTypes.h")).as_posix()}})
        self.assertEqual(replay(text + remark, "Leaf.h"), {})
        for line in (remark.replace("project/", "stale/"), remark.replace(" from ", " into 'Other' from "),
                     remark.replace("EditorEngine.h", "Use.cpp"), ". Other.h\n.. EditorEngine.h\n" + remark):
            self.assertEqual(replay(text + line), {})
        self.assertEqual(replay(text.replace("... Leaf.h\n", "") + remark), {})

    def test_sibling_edge_requires_a_previously_opened_public_subtree(self):
        public = self.root / "Runtime/Public"
        base, peer = public / "Data.h", self.root / "Editor/Public/Panel.h"
        entries = {"SBPRuntime": [str(base)], "SBPEditor": [str(peer)]}
        common = public / "Types.h"
        one = f". {base}\n.. {common}\n... {public / 'Nested.h'}\n"
        two = f". {peer}\n.. {common}\n"
        self.assertEqual(imports._sibling_headers(entries, {}, one + two),
                         {"SBPRuntime": [common.as_posix()]})
        # A future provider, a skipped visit, private or third-party headers
        # and pre-existing base pins must not acquire an inferred edge.
        for trace in [two + one, one.split("...")[0] + two,
                      (one + two).replace(str(common), str(self.root / "Runtime/Private/Types.h")),
                      (one + two).replace(str(common), str(self.root / "Other/Public/Types.h")),
                      f". {peer}\n" + one + two]:
            with self.subTest(trace=trace):
                self.assertEqual(imports._sibling_headers(entries, {}, trace), {})
        self.assertEqual(imports._sibling_headers(entries, {"UERuntime": "pinned"}, one + two), {})

    def test_sibling_edge_is_in_graph_but_keeps_the_original_entry_list(self):
        public = self.root / "Runtime/Public"
        base, peer = public / "Data.h", self.root / "Editor/Public/Panel.h"
        common = public / "Types.h"
        entries = {"SBPRuntime": [str(base)], "SBPEditor": [str(peer)]}
        trace = f". {base}\n.. {common}\n... {public / 'Nested.h'}\n. {peer}\n.. {common}\n"
        out = self.root / "siblings"
        out.mkdir()
        modules, _ = imports._generate_map(None, out, entries, {}, trace)
        self.assertEqual(set(modules), {"UESBPEditor", "UESBPRuntime"})
        self.assertEqual((out / "UESBPEditor.imports.h").read_text(), "#pragma clang module import UESBPRuntime\n")
        self.assertNotIn("Types.h", (out / "module.modulemap").read_text())
        self.assertEqual(json.loads((out / "graph.json").read_bytes())["edges"][0]["include"], common.as_posix())

    def test_unproven_native_coverage_keeps_pinned_module_textual(self):
        base, request, manifest = self.partial_base()
        inputs = json.loads(manifest.read_bytes())["inputs"]
        for record in (b"{", b"{}", json.dumps(dict(generation="e"*32, inputs=inputs)).encode(),
                       json.dumps(dict(generation="f"*32, inputs={})).encode()):
            imports._covered_headers.cache_clear()
            manifest.write_bytes(record)
            self.assertIs(base, self.request_pcm(request, base))
            self.assertFalse(self.pool.jobs)

    def test_prelinked_library_is_not_a_pcm_and_stateful_headers_are_skipped(self):
        self.stub_worker()
        self.base["script_modules"] = []
        self.assertTrue(self.finish(self.request_pcm())["ok"])
        self.assertEqual(self.request_pcm()["script_pcm"], "hit")
        for body in ("int F();", "#pragma once\n// HEADER_UNIT_SKIP\n"):
            self.header.write_text(body)
            self.assertIs(self.base, self.request_pcm())

    def test_never_wait_for_producer_and_retry_failure_with_text(self):
        gate = Event()
        def failed(*_):
            gate.wait(10)
            raise ValueError("incompatible module map")
        with patch.object(imports, "_produce", side_effect=failed) as run:
            try:
                queued = self.request_pcm()
                second = self.request_pcm()
                self.assertEqual(queued["script_pcm_job"], second["script_pcm_job"])
                self.assertEqual(second["script_pcm"], "pending")
                self.assertEqual(second["arguments"], self.base["arguments"])
            finally:
                gate.set()
            self.assertFalse(self.finish(queued)["ok"])
            self.assertEqual(self.request_pcm()["script_pcm"], "cooldown")
            self.assertEqual(run.call_count, 1)
        self.assertFalse(list(self.pool.cache.rglob("current.json")))

    def test_reopen_and_canonical_pins_leave_original_unchanged(self):
        self.stub_worker()
        original = copy.deepcopy(self.base)
        queued = self.request_pcm()
        self.assertEqual(queued["arguments"], original["arguments"])
        first = self.finish(queued)
        self.assertTrue(first["ok"], first)
        self.pool.executor.shutdown()
        self.pool = imports.Pool(self.project, self.session)
        self.addCleanup(self.pool.executor.shutdown)
        ready = self.request_pcm()
        self.assertEqual(ready["script_pcm"], "hit", self.log)
        self.assertNotEqual(self.base["identity"], ready["identity"])
        self.assertEqual(ready["pcm"][:-1], self.base["pcm"])
        self.assertTrue(Path(ready["pcm"][-1]).is_relative_to(self.pool.cache))
        self.assertFalse(any(a.startswith("-fmodules-cache-path") for a in ready["arguments"]))
        self.assertEqual(original, self.base)
        rejected = self.request_pcm(dict(self.request, rejected=[ready["identity"]]))
        self.assertEqual(rejected["script_pcm"], "rejected")
        self.assertEqual(rejected["pcm"], original["pcm"])
        self.assertEqual(self.request_pcm()["identity"], ready["identity"])

    def checked_pcm(self):
        self.stub_worker()
        self.plan["win64_usn_cache"] = True
        self.assertTrue(self.finish(self.request_pcm())["ok"])
        hit = self.request_pcm()
        self.assertEqual(hit["script_pcm"], "hit", self.log)
        pcm = Path(hit["pcm"][-1])
        checks = self.pool.cache.parent / "ImportChecks" / pcm.parents[3].name
        return pcm, checks

    def test_reopen_supplemental_usn_and_reject_same_size_replacement(self):
        pcm, checks = self.checked_pcm()
        published = {str(p): p.read_bytes() for p in self.pool.cache.rglob("*") if p.is_file()}
        self.pool.executor.shutdown()
        self.pool = imports.Pool(self.project, self.session)
        self.addCleanup(self.pool.executor.shutdown)
        self.log.clear()
        self.assertEqual(self.request_pcm()["script_pcm"], "hit")
        self.assertEqual(published, {str(p): p.read_bytes() for p in self.pool.cache.rglob("*") if p.is_file()})
        if not json.loads((checks / "binary-usn-v1.json").read_bytes()):
            self.skipTest("No usable local NTFS journal")
        self.assertTrue(any("SBP binary USN hits=1 " in s for s in self.log), self.log)
        before = pcm.stat()
        for replace in (False, True):
            with self.subTest(replace=replace):
                changed = pcm.with_suffix(".new") if replace else pcm
                changed.write_bytes(b"Other")
                os.utime(changed, ns=(before.st_atime_ns, before.st_mtime_ns))
                if replace:
                    changed.replace(pcm)
                with patch.object(self.pool.executor, "submit", side_effect=OSError("test disabled producer")):
                    self.assertEqual(self.request_pcm()["pcm"], self.base["pcm"])
                pcm.write_bytes(b"Panel")
                self.assertEqual(self.request_pcm()["script_pcm"], "hit")

    def test_supplemental_unavailable_journal_cache_or_write_never_bypasses_checks(self):
        pcm, checks = self.checked_pcm()
        (checks / "binary-usn-v1.json").write_bytes(b"broken")
        self.assertEqual(self.request_pcm()["script_pcm"], "hit")
        with patch.object(imports, "save_caches", side_effect=PermissionError("read-only")):
            self.assertEqual(self.request_pcm()["script_pcm"], "hit")
        before = pcm.stat()
        pcm.write_bytes(b"Other")
        os.utime(pcm, ns=(before.st_atime_ns, before.st_mtime_ns))
        with patch.object(self.pool.executor, "submit", side_effect=OSError("test disabled producer")):
            with patch("BinaryUsn.volume_journal", side_effect=PermissionError("no journal")):
                self.assertEqual(self.request_pcm()["pcm"], self.base["pcm"])
            with imports.locked_cache(checks):
                self.assertEqual(self.request_pcm()["pcm"], self.base["pcm"])
            self.plan["win64_usn_cache"] = False
            self.assertEqual(self.request_pcm()["pcm"], self.base["pcm"])

    def test_supplemental_header_journal_rechecks_content_and_shadowing(self):
        from HeaderJournal import volume_delta
        try:
            volume_delta(self.header.drive, None)
        except OSError as error:
            self.skipTest(f"No readable local NTFS journal: {error}")
        self.check_supplemental_header_edits(journal=True)

    def test_supplemental_header_edits_without_volume_access(self):
        # The same-size edit and newly shadowing header must still be
        # detected when neither journal nor per-file USN proofs are available.
        with patch("HeaderJournal.volume_delta", side_effect=PermissionError("no journal")), \
                patch("BinaryUsn.volume_journal", side_effect=PermissionError("no volume")):
            self.check_supplemental_header_edits(journal=False)

    def check_supplemental_header_edits(self, journal):
        _, checks = self.checked_pcm()
        import BinaryUsn
        from HeaderJournal import HeaderJournal
        from NativeSearch import NativeSearch

        def read():
            search = NativeSearch()
            search.begin()
            native = imports._build(self.project, self.root / "surface", self.plan, search)
            native.header_cache = BinaryUsn.BinaryUsnCache(native.cache / "header-usn-v1.json")
            native.header_prefixes = (str(self.header.parent) + os.sep,)
            native.header_journal = HeaderJournal(native.header_cache, [self.header.parent])
            return self.pool.apply(self.base, self.request, self.headers, self.index, self.plan,
                                   None, self.log.append, native)

        self.assertEqual(read()["script_pcm"], "hit")
        self.assertEqual(read()["script_pcm"], "hit")
        index = checks / "header-usn-v1.json"
        if journal:
            self.assertTrue(json.loads(index.read_bytes()))
            self.assertRegex("\n".join(self.log), r"SBP header journal hits=[1-9]\d* ")
        else:
            self.assertFalse(index.exists())
            self.assertRegex("\n".join(self.log), r"SBP header USN hits=0 tracked=0 fallbacks=[1-9]")
        original, before = self.header.read_bytes(), self.header.stat()
        self.header.write_bytes(original.replace(b"Value", b"Other"))
        os.utime(self.header, ns=(before.st_atime_ns, before.st_mtime_ns))
        with patch.object(self.pool.executor, "submit", side_effect=OSError("test disabled producer")):
            self.assertEqual(read()["pcm"], self.base["pcm"])
            self.header.write_bytes(original)
            self.assertEqual(read()["script_pcm"], "hit")
            (self.header.parent / "New.h").touch()
            self.assertEqual(read()["pcm"], self.base["pcm"])

    def test_invalidate_on_content_shadowing_damage_and_macro_change(self):
        self.stub_worker()
        self.assertTrue(self.finish(self.request_pcm())["ok"])
        old = self.request_pcm()
        self.assertEqual(old["script_pcm"], "hit")
        # Preserve size and mtime, as with some source-control syncs.
        stat = self.header.stat()
        self.header.write_text("#pragma once\nint Other();\n")
        os.utime(self.header, ns=(stat.st_atime_ns, stat.st_mtime_ns))
        for event in ("content", "new search directory", "pcm damage", "new macro", "new parent"):
            if event == "new search directory":
                (self.root / "Scripts").mkdir()
                (self.root / "Scripts/Optional.h").touch()
            elif event == "pcm damage":
                Path(self.request_pcm()["pcm"][-1]).write_bytes(b"dirty")
            elif event == "new macro":
                self.base["arguments"].append("-DAPP_VERSION=2")
            elif event == "new parent":
                self.base["identity"] = "next-base"
            result = self.request_pcm()
            self.assertEqual(result["script_pcm"], "queued", event)
            self.assertEqual(result["pcm"], self.base["pcm"])
            self.assertTrue(self.finish(result)["ok"])
            self.assertEqual(self.request_pcm()["script_pcm"], "hit")
        self.assertTrue(Path(old["pcm"][-1]).exists())

    def test_missing_module_input_never_publishes(self):
        self.stub_worker()
        with patch.object(Build, "module_inputs", side_effect=ValueError("invalid input")):
            self.assertFalse(self.finish(self.request_pcm())["ok"])
        self.assertFalse(list(self.pool.cache.rglob("current.json")))

    def test_incomplete_cached_input_list_is_not_recertified(self):
        self.stub_worker()
        self.assertTrue(self.finish(self.request_pcm())["ok"])
        index = next(self.pool.cache.rglob("current.json"))
        record = json.loads(index.read_bytes())
        del record["inputs"][str(self.header)]
        index.write_text(json.dumps(record))
        replacement = self.request_pcm()
        self.assertEqual(replacement["script_pcm"], "queued")
        self.assertTrue(self.finish(replacement)["ok"])

    def test_custom_ubt_include_root_and_private_exclusion(self):
        for area in ("API", "Private"):
            root = self.module / area
            root.mkdir()
            header = root / "Test.hpp"
            header.write_text("#pragma once\n")
            self.index.modules["Panel"]["PublicIncludePaths"] = [str(root)]
            surface = imports._surface(dict(bases=[], includes='#include "Test.hpp"'),
                                       {"Test.hpp": ("Panel", header)}, self.index, [])
            self.assertEqual(bool(surface), area == "API")

    def test_preferred_native_uses_the_actual_generated_header_overlay(self):
        self.stub_worker()
        gen = self.root / "Saved/UECling/TypedActions-Game/typed-current/Generated"
        gen.mkdir(parents=True)
        extra = ["-iquote", str(gen), "-DGAME_API=", "-DGAME_NON_ATTRIBUTED_API="]
        request = dict(self.request, generated_arguments=extra)
        self.assertTrue(self.finish(self.request_pcm(request))["ok"])
        with_headers = self.request_pcm(request)
        self.assertEqual(with_headers["script_pcm"], "hit")
        offset = with_headers["arguments"].index("-iquote")
        self.assertEqual(with_headers["arguments"][offset:offset + 4], extra)
        self.assertEqual(self.request_pcm()["script_pcm"], "queued")

    def test_background_directory_reader_isolated(self):
        search = imports.NativeSearch()
        search.begin()
        cache = self.session
        search.paths[str(self.module), cache] = self.module
        search.records[self.module, cache] = {}, ("fingerprint", frozenset())
        reader = search.fork_inventories(cache)
        reader.begin()
        self.assertEqual(reader.get((self.module, cache))[0], "fingerprint")
        reader.records.clear()
        self.assertIn((self.module, cache), search.records)
        self.assertEqual(search.epoch, 1)


if __name__ == "__main__":
    unittest.main()
