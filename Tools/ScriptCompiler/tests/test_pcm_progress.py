"""Progress is advisory. Only module validation is allowed to publish a cache."""
from contextlib import contextmanager, nullcontext
import json
from pathlib import Path
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildTypedScripts import TypedBuild
from NativeEditorPCM import EditorSurfaceBuild
from PcmProgress import observe_modules
from TypedBuildService import EditorBuild, JobProgress


class PcmFeedback(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.generation = self.root / "current"
        self.generation.mkdir()
        self.flags = ["-fmodules-cache-path=" + self.generation.as_posix()]
        self.key = {"native_modules": ["UECore", "UESlate"]}
        self.progress = JobProgress(self.root, "editor.")
        self.plan = dict(version=1, cache="cache", worker="worker.exe")

    def test_cold_count_is_live_scoped_and_stops_before_verification(self):
        (self.root / "stale.pcm").touch()
        seen = threading.Event()
        events = []

        def record(done, total, active):
            events.append((done, total, active))
            if done == 1:
                seen.set()

        with observe_modules(self.flags, self.key, {}, record, interval=.01):
            self.assertEqual(events, [(0, 2, "")])
            folder = self.generation / "hash"
            folder.mkdir()
            (folder / "UESlate.pcm.lock").touch()
            (folder / "UECore.pcm").touch()
            self.assertTrue(seen.wait(5))
            (folder / "UESlate.pcm.lock").unlink()
            (folder / "UESlate.pcm").touch()
        self.assertIn((1, 2, "UESlate"), events)
        self.assertEqual(events[-1], (2, 2, ""))
        self.assertFalse(any(t.name == "UECling.PcmProgress" for t in threading.enumerate()))

    def test_native_reader_never_creates_a_progress_thread_or_a_marker(self):
        modules = {"UECore.pcm": "a", "UESlate.pcm": "b"}
        with patch("PcmProgress.threading.Thread", side_effect=AssertionError("read-only")):
            with observe_modules([], self.key, modules, self.fail):
                pass
            build = EditorSurfaceBuild(self.root / "plan.json", self.plan, None, self.fail)
            build.pcm_progress = self.progress
            build.native_module_sets = {"map": self.key["native_modules"]}
            with patch.object(build, "header_modules", return_value=nullcontext(modules)):
                with build.consumer_modules("map", {}, []) as actual:
                    self.assertIs(actual, modules)
        self.assertEqual(self.progress.markers, [])

    def test_native_service_uses_request_prefix_and_finishes_with_verification(self):
        build = EditorSurfaceBuild(self.root / "plan.json", self.plan, None, lambda _: None)
        build.native_module_sets = {"map": self.key["native_modules"]}
        build.pcm_progress = self.progress
        with patch.object(build, "header_modules", return_value=nullcontext({})):
            with build.consumer_modules("map", {}, self.flags):
                start = json.loads((self.root / "editor.stage-0.json").read_text())
                self.assertEqual((start["stage"], start["written"], start["total"]), ("pcm", 0, 2))
                self.assertFalse((self.root / "stage-0.json").exists())
                (self.generation / "UECore.pcm").touch()
                (self.generation / "UESlate.pcm").touch()
        self.assertEqual(self.progress.markers[-2]["written"], 2)
        self.assertEqual(self.progress.markers[-1]["stage"], "verify")

    def test_short_script_extension_is_reported_even_between_polls(self):
        build = EditorBuild(self.root / "plan.json", self.plan, self.root)
        old = self.generation / "UECore.pcm"
        new = self.generation / "UESlate.pcm"
        old.touch()
        inputs = {str(old): "old"}

        @contextmanager
        def implicit(*_):
            yield inputs
            if new.exists():
                inputs[str(new)] = "added"

        with patch.object(TypedBuild, "header_modules", side_effect=implicit):
            build.stage = "compile"
            with build.header_modules(None, {}, self.flags):
                pass
            self.assertEqual(build.progress.markers[-1]["stage"], "compile")
            with build.header_modules(None, {}, self.flags):
                new.touch()
        markers = build.progress.markers
        self.assertEqual([s["stage"] for s in markers], ["profile", "compile", "pcm", "compile"])
        self.assertEqual((markers[-2]["written"], markers[-2]["total"]), (1, 0))
        self.assertEqual(build.new_pcms, {str(new)})
        self.assertEqual(build.cached_pcms, {str(old)})

    def test_same_job_identifies_new_batches_without_counting_cache_hits(self):
        build = EditorBuild(self.root / "plan.json", self.plan, self.root)
        first, hit, second = {}, {"UECore.pcm": "cached"}, {}
        with patch.object(TypedBuild, "header_modules", side_effect=[nullcontext(x) for x in (first, hit, second)]):
            for modules in (first, hit, second):
                with build.header_modules(None, self.key, []):
                    modules["UECore.pcm"] = "cached"
        batches = [s["batch"] for s in build.progress.markers if s["stage"] == "pcm"]
        self.assertEqual(batches, [1, 2])

    def test_failed_writer_stops_observer_and_never_claims_verification(self):
        build = EditorSurfaceBuild(self.root / "plan.json", self.plan, None, lambda _: None)
        build.native_module_sets = {"map": self.key["native_modules"]}
        build.pcm_progress = self.progress
        with patch.object(build, "header_modules", return_value=nullcontext({})):
            with self.assertRaisesRegex(ValueError, "compile"):
                with build.consumer_modules("map", {}, self.flags):
                    raise ValueError("compile")
        self.assertEqual([s["stage"] for s in self.progress.markers], ["pcm"])
        self.assertFalse(any(t.name == "UECling.PcmProgress" for t in threading.enumerate()))

    def test_unwritable_marker_does_not_change_the_build_result(self):
        notes = []
        with patch("TypedBuildService.write_json", side_effect=OSError("test")):
            self.progress.publish("pcm", notes.append, written=0, total=2)
        self.progress.publish("verify")
        self.assertEqual(len(notes), 1)
        self.assertEqual([m["stage"] for m in self.progress.markers], ["pcm", "verify"])
        self.assertEqual(json.loads((self.root / "editor.stage-0.json").read_text())["stage"], "verify")
