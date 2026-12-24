"""Cold, cancelled and stale provisional replies can never satisfy an OBJ action."""
from pathlib import Path
from types import SimpleNamespace
import json
import os
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import compiler_arguments, digest, module_flags, readonly_module_args
from BuildTypedScripts import _script_input
from EarlyClones import EarlyClones, overlap_budget
from FileClone import FileClonePool, FileDiagnostic
from TypedBuildService import EditorBuild


def snapshot(paths):
    return {str(p): digest(p) for p in paths}


class EarlyCloneTests(unittest.TestCase):
    def test_only_use_spare_resources(self):
        def count(idle=94, cores=36, gb=40):
            return overlap_budget(4, cores, (10, 50), (10 + idle, 150), gb << 30)
        self.assertEqual(count(), 6)
        self.assertEqual(count(gb=9), 5)
        self.assertLessEqual(count(gb=6), 2)
        self.assertLessEqual(count(cores=6), 4)
        self.assertLessEqual(count(idle=40), 4)
        self.assertEqual(count(idle=2), 0)
        self.assertEqual(overlap_budget(4, 36, None, None, None), 4)
        self.assertEqual(overlap_budget(3, 36, (10, 10), (10, 10), 12 << 30), 3)

    def test_private_directories_are_lexical_and_isolated(self):
        for a in ("Scripts", "Scratch", "ScriptsPlus", "Scripts/nested", "other/scripts"):
            for b in ("Scripts", "SCRIPTS", "ScriptsPlus", "Scripts/nested"):
                roots = (Path(b), "Generated")
                name = str(Path(a) / "Member.h")
                self.assertEqual(_script_input(name, roots), any(Path(name).is_relative_to(r) for r in roots))

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name).resolve()
        self.src = root / "Scripts/A.cpp"
        self.local = root / "Scripts/A.h"
        self.worker = root / "Compiler.exe"
        self.warm = root / "Empty.h"
        self.pcm = root / "Foo.pcm"
        self.obj = root / "normal/A.obj"
        self.deps = self.obj.with_suffix(".d")
        self.src.parent.mkdir()
        self.obj.parent.mkdir()
        for f in (self.src, self.local, self.warm, self.pcm, self.worker):
            f.write_text(f.name)
        self.flags = ["-fno-implicit-modules", f"-fmodule-file=Foo={self.pcm}"]
        self.inv = {"scripts": "unchanged"}
        self.build = SimpleNamespace(cache=root, directory=root, scan_jobs=4, registration_directory=None,
            script_header_root=None, global_inputs=[], changed_script_stems={"a"}, report=Mock(),
            snapshot=snapshot, path=Path, unchanged=lambda d: all(digest(Path(k)) == v for k,v in d.items()))
        self.slot = Mock(previous_tu=None, inputs={})
        self.slot.process.poll.return_value = None
        self.slot.key = root, root, self.flags, self.inv, snapshot([self.worker, self.warm]), True
        self.pool = SimpleNamespace(registration=Mock(previous_tu=None), slots=[self.slot], recipes={})
        self.paths = {self.src, self.local, self.warm, self.pcm}
        self.node = dict(id="A", source=str(self.src))
        self.slot.receive.side_effect = self.receive

    def receive(self, _build, _header, _flags, _src, obj, depfile, _read, *, provisional):
        self.assertTrue(provisional)
        obj.write_bytes(b"object")
        depfile.write_bytes(b"real compiler dependencies")
        return self.paths

    def launch(self, job, count=1, cap="6"):
        job.modules = {"A": {"modules": ["Foo"], "libraries": ["Foo.lib"]}}
        job.remember(self.slot, self.build, self.warm, self.src, self.obj, set(self.paths))
        self.local.write_text("Edited")
        with patch("EarlyClones.overlap_budget", return_value=6), patch.dict(os.environ, UECLING_OVERLAP_LIMIT=cap):
            job.start(self.build, [self.node] + [dict(id=str(i)) for i in range(count-1)])
        self.assertFalse(self.obj.exists())

    def take(self, job, *, inventory=None, flags=None):
        return job.take(self.build, self.worker, self.warm, flags or self.flags, inventory or self.inv,
                        self.src, self.obj, self.deps)

    def test_cpp_can_start_before_a_scan_hit_and_tracks_undo(self):
        self.build.typed_clones = True
        self.build.changed_script_stems = set()
        original = self.src.read_bytes()
        self.pool.last_sources = {self.src: digest(self.src)}
        with EarlyClones(self.pool) as initial:
            initial.modules = {"A": {}}
            initial.remember(self.slot, self.build, self.warm, self.src, self.obj, self.paths)
        with patch("EarlyClones.overlap_budget", return_value=4):
            for content in (b"new body", original):
                with EarlyClones(self.pool) as job:
                    job.start_body(self.build, [self.node])
                    self.assertFalse(job.pending)
                    self.src.write_bytes(content)
                    job.start_body(self.build, [self.node])
                    self.assertEqual(list(job.pending), [self.slot])
                    self.assertEqual(self.build.scan_jobs, 3)
                    job.modules = {"A": {}}
                    job.drain(self.build)
                    self.assertEqual(self.build.scan_jobs, 4)
                    self.assertEqual(self.take(job), self.paths)
                    self.pool.last_sources = {self.src: digest(self.src)}
            self.assertEqual(self.slot.dispatch.call_count, 2)

    def test_cpp_hint_never_bypasses_a_changed_environment(self):
        self.build.typed_clones = True
        self.pool.last_sources = {self.src: digest(self.src)}
        with EarlyClones(self.pool) as job, patch("EarlyClones.overlap_budget", return_value=4):
            job.modules = {"A": {}}
            job.remember(self.slot, self.build, self.warm, self.src, self.obj, self.paths)
            self.src.write_text("edited")
            job.start_body(self.build, [self.node])
            self.assertFalse(job.pending)  # Header edits retain scheduling priority.
            self.build.changed_script_stems.clear()
            self.build.scan_jobs = 1
            job.start_body(self.build, [self.node])
            self.assertFalse(job.pending)
            self.build.scan_jobs = 4
            job.start_body(self.build, [self.node])
            job.drain(self.build)
            self.assertIsNone(self.take(job, inventory={"scripts": "new header"}))
            self.assertFalse(self.obj.exists())

    def test_link_report_does_not_change_the_previous_compile_plan(self):
        with EarlyClones(self.pool) as job:
            self.launch(job)
            job.modules["A"].update(depfile_pcm_modules=["Foo"], import_dependencies=["Bar"])
            job.modules["A"]["libraries"].append("Bar.lib")
            job.modules = {"A": {"modules": ["Foo"], "libraries": ["Foo.lib"]}}
            job.drain(self.build)
            self.assertEqual(self.take(job), self.paths)

    def test_restart_recreates_a_proof_only_from_verified_context_and_current_inputs(self):
        b = self.build
        b.clone_worker, b.clone_header = self.worker, self.warm
        module = b.cache / "module.modulemap"
        module.write_text("module Foo {}")
        pcm = b.cache / "pcm" / self.pcm.name
        pcm.parent.mkdir()
        pcm.write_bytes(self.pcm.read_bytes())
        deps = [str(p) for p in (self.src, self.warm, self.local, pcm, module)]
        b.actions = {"obj-A": {"inputs": deps}}
        context = self.obj.with_name("module-context.json")
        key = dict(arguments=["-DCURRENT=1"], include_dirs=[], system_include_dirs=[],
                   inventory=self.inv, header_module_map=str(module))
        flags = compiler_arguments(key) + readonly_module_args(module_flags(module), [str(pcm)])
        outputs = {"obj": self.obj, "context": context}

        def restore(*, corrupt=False, **replace):
            record = dict(pcm=[str(pcm)], arguments=flags[1:],
                          clone_evidence={"dependencies": deps, "trace": "verified"})
            context.write_text(json.dumps({**record, **replace}))
            b.hashes = snapshot([context])
            if corrupt:
                context.write_bytes(context.read_bytes() + b" ")
            self.pool.recipes.clear()
            with EarlyClones(self.pool) as job:
                job.modules = {"A": {}}
                job.discovery = Mock(seeds={"A": ()})
                job.discovery.capture.return_value = SimpleNamespace(trace="verified")
                job.restore(b, key, self.src, outputs)
                return self.pool.recipes.get("A.obj")

        restored = restore()
        self.assertEqual(restored.key[2], flags)
        self.assertEqual(restored.key[4], snapshot([self.worker, self.warm]))
        self.assertIsNone(restore(corrupt=True))
        self.assertIsNone(restore(arguments=["-DDIFFERENT=1"]))
        self.assertIsNone(restore(pcm=[str(self.pcm)]))
        self.assertIsNone(restore(clone_evidence=None))
        self.assertIsNone(restore(clone_evidence={"dependencies": deps, "trace": "changed"}))
        self.assertIsNone(restore(clone_evidence={"dependencies": deps + ["extra.h"], "trace": "verified"}))
        self.assertIsNone(restore(clone_evidence={"dependencies": deps[1:], "trace": "verified"}))
        self.slot.dispatch.assert_not_called()

    def test_empty_pool_restores_two_verified_tus_in_one_bounded_batch(self):
        self.build.typed_clones = True
        self.build.scan_executable = self.worker
        sibling = Mock(previous_tu=None, process=None, key=self.slot.key)
        self.slot.process = None
        self.pool.slots.append(sibling)
        nodes = [self.node, dict(id="B", source=str(self.src))]
        with EarlyClones(self.pool) as job, patch("EarlyClones.memory_available", return_value=12 << 30), \
                patch("EarlyClones.overlap_budget", return_value=4):
            job.modules = {"A": {}, "B": {}}
            for slot, name in zip(self.pool.slots, ("A", "B")):
                job.remember(slot, self.build, self.warm, self.src, self.obj.with_name(name + ".obj"), self.paths)
                slot.previous_tu = None
            job.start(self.build, nodes, allow_defer=True)
            self.assertEqual(len(job.pending), 2)
            self.assertEqual(self.build.scan_jobs + len(job.pending), 4)
            for slot in self.pool.slots:
                slot.dispatch.assert_called_once()

    def test_evicted_file_recipe_uses_an_idle_slot_and_keeps_final_validation(self):
        self.build.typed_clones = True
        self.build.scan_executable = self.worker
        with EarlyClones(self.pool) as first:
            first.modules = {"A": {"modules": ["Foo"]}}
            first.remember(self.slot, self.build, self.warm, self.src, self.obj, self.paths)
        self.slot.previous_tu = None
        self.local.write_text("Edited")
        with EarlyClones(self.pool) as job, patch("EarlyClones.overlap_budget", return_value=4):
            job.start(self.build, [self.node])
            self.slot.prepare.assert_called_once()
            self.slot.dispatch.assert_called_once()
            job.drain(self.build)
            job.modules = {"A": {"modules": ["Changed"]}}
            self.assertIsNone(self.take(job))
            self.assertFalse(self.obj.exists())

    def test_evicted_recipes_are_bounded_and_require_the_same_worker_and_pcm(self):
        self.build.typed_clones = True
        self.build.scan_executable = self.worker
        with EarlyClones(self.pool) as job, patch("EarlyClones.overlap_budget", return_value=4):
            for i in range(24):
                name = "Older" + str(i)
                job.modules[name] = {}
                job.remember(self.slot, self.build, self.warm, self.src, self.obj.with_name(name + ".obj"), self.paths)
            self.assertEqual(len(self.pool.recipes), 16)
            self.assertNotIn("Older0.obj", self.pool.recipes)
            job.modules["A"] = {}
            job.remember(self.slot, self.build, self.warm, self.src, self.obj, self.paths)
            self.slot.previous_tu = None
            self.build.scan_executable = self.local
            job.start(self.build, [self.node])
            self.build.scan_executable = self.worker
            self.pcm.write_text("New PCM")
            job.start(self.build, [self.node])
            self.slot.prepare.assert_not_called()
            self.slot.dispatch.assert_not_called()

    def test_no_overlap_still_requires_a_real_child_at_the_object_stage(self):
        with EarlyClones(self.pool) as job, patch("EarlyClones.overlap_budget", return_value=0), \
                patch("EarlyClones.memory_available", return_value=8 << 30):
            job.modules = {"A": {"modules": ["Foo"]}}
            job.remember(self.slot, self.build, self.warm, self.src, self.obj, self.paths)
            job.discovery = SimpleNamespace(proposals={"A": self.slot.previous_tu}, verify=False)
            job.start(self.build, [self.node], allow_defer=True)
            self.slot.dispatch.assert_not_called()
            self.assertEqual(self.build.scan_jobs, 4)
            self.assertIn("A", job.deferred)
            job.start_deferred(self.build)
            self.slot.dispatch.assert_called_once()
            self.assertNotIn("A", job.deferred)
            job.drain(self.build)
            self.assertEqual(self.take(job), self.paths)
            self.assertEqual(self.build.scan_jobs, 4)

    def test_partial_overlap_never_reuses_a_busy_parent_or_loses_the_slot_limit(self):
        sibling = Mock(previous_tu=None, inputs={}, key=self.slot.key)
        sibling.process.poll.return_value = None
        sibling.receive.side_effect = self.receive
        self.pool.slots.append(sibling)
        with EarlyClones(self.pool) as job, patch("EarlyClones.memory_available", return_value=12 << 30), \
                patch("EarlyClones.overlap_budget", return_value=3):
            job.modules = {"A": {}, "B": {}}
            job.remember(self.slot, self.build, self.warm, self.src, self.obj, self.paths)
            job.remember(sibling, self.build, self.warm, self.src, self.obj.with_name("B.obj"), self.paths)
            job.discovery = SimpleNamespace(proposals=job.modules, verify=False)
            job.start(self.build, [self.node, dict(id="B", source=str(self.src))], allow_defer=True)
            self.assertEqual(list(job.pending), [self.slot])
            self.assertEqual(list(job.deferred), ["B"])
            self.assertEqual(self.build.scan_jobs, 2)
            sibling.dispatch.assert_not_called()
            job.start_deferred(self.build)
            self.assertFalse(job.deferred)
            self.assertEqual(len(job.pending), 2)
            for slot in self.pool.slots:
                slot.dispatch.assert_called_once()
            job.drain(self.build)
            self.assertEqual(self.build.scan_jobs, 4)
            self.assertEqual(set(job.ready), {"A.obj", "B.obj"})

    def test_no_deferred_child_without_memory_or_proposal(self):
        with patch("EarlyClones.overlap_budget", return_value=0):
            for start, later, proposed in ((4, 9, True), (9, 4, True), (9, 9, False)):
                with EarlyClones(self.pool) as job:
                    job.modules = {"A": {}}
                    job.remember(self.slot, self.build, self.warm, self.src, self.obj, self.paths)
                    job.discovery = SimpleNamespace(proposals={"A": object()} if proposed else {}, verify=False)
                    with patch("EarlyClones.memory_available", return_value=start << 30):
                        job.start(self.build, [self.node], allow_defer=True)
                    with patch("EarlyClones.memory_available", return_value=later << 30):
                        job.start_deferred(self.build)
                    self.slot.dispatch.assert_not_called()
                    self.assertFalse(job.pending)

    def test_authoritative_miss_claims_the_checked_result_once(self):
        with EarlyClones(self.pool) as job:
            self.launch(job)
            self.slot.dispatch.assert_called_once()
            job.drain(self.build)
            self.assertFalse(self.obj.exists())
            self.assertEqual(self.take(job), self.paths)
            self.assertEqual(self.obj.read_bytes(), b"object")
            self.assertEqual(self.deps.read_bytes(), b"real compiler dependencies")
            self.assertIsNone(self.take(job))
        self.assertFalse(list(self.build.cache.glob("early-*")))

    def test_single_script_with_cached_registration_claims_before_direct_dispatch(self):
        # A single authored CPP and an ordinary registration cache hit use
        # the direct pool path. No batch scheduler or fill callback is active.
        b = self.build
        b.typed_clones = b.clone_registration = b.overlap_registration = True
        b.clone_objects = {"A"}
        b._compile_objects = lambda *args: EditorBuild._compile_objects(b, *args)
        registration = dict(id="registration", header_module_map="test.modulemap")
        with FileClonePool(1) as pool, EarlyClones(self.pool) as job:
            b.early_clones, b.file_parent = job, pool
            self.launch(job)
            normal = Mock(return_value=self.paths)
            pool.slots[0].compile = normal

            def compile_one(node, parent, suffix, **kwargs):
                if node is registration:
                    return "registration.obj"
                self.assertIsNone(pool.fill)
                result = pool.compile(b, self.worker, self.warm, self.flags, self.inv,
                                      self.src, self.obj, self.deps, None, None)
                self.assertEqual(result, self.paths)
                return self.obj

            b.compile = compile_one
            outputs = EditorBuild.objects(b, [self.node, registration], {})
            normal.assert_not_called()
            self.assertEqual(outputs, {"A": self.obj, "registration": "registration.obj"})
            self.assertFalse(job.ready)
            self.assertEqual(self.obj.read_bytes(), b"object")
            self.assertEqual(self.deps.read_bytes(), b"real compiler dependencies")
            self.slot.dispatch.assert_called_once()

    def test_direct_pool_recompiles_only_after_rejecting_changed_environment(self):
        with FileClonePool(1) as pool, EarlyClones(self.pool) as job:
            self.build.early_clones = job
            self.launch(job)
            job.drain(self.build)
            normal = Mock(return_value=self.paths)
            pool.slots[0].compile = normal
            result = pool.compile(self.build, self.worker, self.warm, [*self.flags, "-DCHANGED"], self.inv,
                                  self.src, self.obj, self.deps, None, None)
            normal.assert_called_once()
            self.build.report.assert_called_with("early clone discarded A.obj: environment changed (flags)")
            self.assertEqual(result, self.paths)
            self.assertFalse(job.ready)
            self.assertFalse(self.obj.exists())

    def test_unused_provisional_object_reports_an_authoritative_cache_hit(self):
        b = self.build
        with EarlyClones(self.pool) as job:
            b.early_clones, b.built_actions = job, []
            self.launch(job)
            b._compile_objects = lambda nodes, layers: {"A": "cached.obj"}
            self.assertEqual(EditorBuild.objects(b, [self.node], {}), {"A": "cached.obj"})
            b.report.assert_called_with("early clone unused A.obj: OBJ cache hit")
            self.assertFalse(self.obj.exists())

    def test_failure_is_only_reported_for_an_identical_main_file_action(self):
        b = self.build
        b.typed_clones, b.regular_files = True, set()
        b.changed_script_stems.clear()
        for case in ("match", "old worker", "header", "different dependencies", "new flags",
                     "truncated", "bad list", "new edit", "cache hit"):
            with self.subTest(case=case), EarlyClones(self.pool) as job:
                b.record_log = Mock()
                job.modules = {"A": {}}
                job.remember(self.slot, b, self.warm, self.src, self.obj, self.paths)
                self.pool.last_sources = {self.src: digest(self.src)}
                self.src.write_text("bad body " + case)
                with patch("EarlyClones.overlap_budget", return_value=4):
                    job.start_body(b, [self.node])
                _, _, folder = job.pending[self.slot]
                origin = self.local if case == "header" else self.src
                message = f"{origin.as_posix()}:3:6: error: unknown name"
                (folder / "clone.log").write_text(message + ("" if case == "truncated" else "\n"),
                                                  encoding="utf-8")
                if case != "old worker":
                    files = self.paths - {self.local} if case == "different dependencies" else self.paths
                    inputs = "UEClingDependencies:" + "".join(f' "{p.as_posix()}"' for p in files)
                    (folder / "clone-error.d").write_text("bad" if case == "bad list" else inputs, encoding="utf-8")
                self.slot.receive.side_effect = FileDiagnostic("speculative failure")
                job.drain(b)
                self.assertFalse(job.ready)
                b.record_log.assert_not_called()
                if case == "match":
                    with self.assertRaises(FileDiagnostic):
                        self.take(job)
                    log = self.obj.parent / "clone.log"
                    b.record_log.assert_called_once_with(log)
                    self.assertEqual(log.read_text(encoding="utf-8").strip(), message)
                    self.assertIsNone(self.take(job))
                    log.unlink()
                elif case == "new edit":
                    self.src.write_text("a newer body")
                    with self.assertRaisesRegex(ValueError, "Input changed"):
                        self.take(job)
                elif case != "cache hit":
                    flags = [*self.flags, "-DCHANGED"] if case == "new flags" else self.flags
                    self.assertIsNone(self.take(job, flags=flags))
                    b.record_log.assert_not_called()
                self.assertFalse(self.obj.exists() or self.deps.exists())

    def test_no_spare_slot_or_no_header_edit(self):
        with EarlyClones(self.pool) as job:
            self.launch(job, count=4, cap="4")
            self.build.changed_script_stems.clear()
            job.start(self.build, [self.node])
            self.slot.dispatch.assert_not_called()

    def test_drain_after_discovery_error(self):
        with self.assertRaisesRegex(ValueError, "discovery"):
            with EarlyClones(self.pool) as job:
                self.launch(job)
                raise ValueError("discovery")
        self.slot.wait.assert_called_once()
        self.slot.close.assert_called_once()
        self.assertFalse(self.obj.exists())
        self.assertFalse(list(self.build.cache.glob("early-*")))

    def test_changed_input_plan_or_real_dependency_forces_retry(self):
        for change in ("pcm", "scan", "macro", "order", "worker", "new-include", "diagnostic"):
            with self.subTest(change=change), EarlyClones(self.pool) as job:
                self.slot.receive.side_effect = self.receive
                self.launch(job)
                if change == "new-include":
                    self.paths.add(self.obj.with_name("Unseen.h"))
                if change == "diagnostic":
                    self.slot.receive.side_effect = FileDiagnostic("speculation failed")
                job.drain(self.build)
                self.paths.discard(self.obj.with_name("Unseen.h"))
                options = {}
                if change == "scan":
                    job.modules = {"A": {"modules": ["Bar"], "libraries": ["Bar.lib"]}}
                if change in ("macro", "pcm"):
                    options["flags"] = [*self.flags, "-DFLAG=1" if change == "macro" else "-fmodule-file=Bar=b"]
                if change == "order":
                    options["inventory"] = {"scripts": "earlier candidate"}
                if change == "worker":
                    self.worker.write_bytes(b"new")
                self.assertIsNone(self.take(job, **options))
                self.assertFalse(self.obj.exists())
                self.worker.write_text(self.worker.name)

    def test_edit_between_dispatch_and_take_invalidates_the_whole_plan(self):
        for path in (self.local, self.warm):
            with self.subTest(path=path), EarlyClones(self.pool) as job:
                self.launch(job)
                job.drain(self.build)
                path.write_text("A second edit during discovery")
                with self.assertRaisesRegex(ValueError, "Input changed during early compilation"):
                    self.take(job)
                self.assertFalse(self.obj.exists())
                self.assertFalse(self.deps.exists())

    def test_stale_parent_or_pcm_is_not_dispatched(self):
        with EarlyClones(self.pool) as job:
            self.launch(job, count=4, cap="4")
            self.pcm.write_text("changed")
            with patch("EarlyClones.overlap_budget", return_value=6):
                job.start(self.build, [self.node])
            self.slot.dispatch.assert_not_called()
