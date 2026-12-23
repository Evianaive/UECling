"""Only a verified private native environment can serve a script edit."""
from contextlib import ExitStack
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import digest
from NativeUht import _cache_key
import ResidentUht


class ResidentTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.header = self.root / "Test.h"
        self.header.write_bytes(b"script")
        self.engine = self.root / "Core.h"
        self.engine.write_bytes(b"native")
        self.native = {str(self.engine): digest(self.engine)}
        self.modules = [{"Name": "Core", "SaveExportedHeaders": False},
                        {"Name": "GameScripts", "SaveExportedHeaders": True}]
        self.data = {"Modules": self.modules, "TargetSettings": {"CompiledInObjectFormat": "Params"}}
        self.worker = Mock(checked_seed=None)
        self.owner = SimpleNamespace(resident=self.worker, disabled_resident=None)
        self.build = SimpleNamespace(resident_mode="on", report=Mock())
        self.worker.run.side_effect = self.resident
        self.content = b"same registration"
        self.bad_receipt = False
        self.control = patch("NativeUht._host_pass", side_effect=self.stock)
        self.stock_call = self.control.start()
        self.addCleanup(self.control.stop)
        self.requests = 0

    def resident(self, build, dotnet, ubt, project, plan, stamp, log, *, seed):
        self.assertEqual(len(seed.split()), 2)
        self.assertEqual(digest(plan.with_suffix(".native.uhtmanifest")), seed.split()[1])
        data = json.loads(plan.read_bytes())
        self.assertEqual(Path(data["Modules"][-1]["OutputDirectory"]), plan.parent / "uht")
        self.assertNotEqual(plan.parent, self.job)
        (plan.parent / "uht/Test.gen.cpp").write_bytes(self.content)
        seen = {str(plan): digest(plan), str(self.header): digest(self.header), **self.native}
        if self.bad_receipt:
            seen[str(self.engine)] = "0" * 64
        plan.with_suffix(".reads.json").write_text(json.dumps(seen))
        log.write_text("isolated")
        return 0

    def stock(self, build, host, dotnet, ubt, project, plan, stamp, log, data, expected, native):
        (plan.parent / "uht/Test.gen.cpp").write_bytes(b"same registration")
        log.write_text("stock")
        return 0

    def attempt(self):
        self.requests += 1
        self.job = self.root / str(self.requests)
        (self.job / "uht").mkdir(parents=True)
        self.log = self.job / "generator.log"
        self.result = self.job / "uht/Test.gen.cpp"
        return ResidentUht.run(self.build, self.owner, None, None, None, self.job / "script.uhtmanifest",
                               "tool-id", self.log, self.data,
                               {**self.native, str(self.header): digest(self.header)}, self.native)

    def prime(self, *, seed=None, slots=4):
        self.modules[0]["PublicHeaders"] = [str(self.engine)]
        self.job = self.root / "current"
        metadata = self.root / "metadata.json"
        key = _cache_key(self.data, "tool-id", self.native)
        metadata.write_text(json.dumps({"warmup": {"modules": ["Core"], "seed": seed or key}}))
        # The original target contains headers outside the selected closure.
        original = {"Modules": [dict(self.modules[0], PublicHeaders=[str(self.engine), str(self.root / "Unused.h")])]}
        owner = SimpleNamespace(resident=None, process=None, disabled_resident=None, close=Mock())
        build = self.build
        build.uht_host, build.cache = owner, self.root
        build.native_uht_headers = self.native
        build.scan_jobs = slots
        with patch("NativeUht.make_manifest", return_value=dict(self.data)), \
                patch("NativeUhtHost.UhtHost", return_value=self.worker), ExitStack() as stack:
            build.uht_startup = stack
            ResidentUht.prime(build, None, None, None, "tool-id", original, [self.header],
                              {"module": "GameScripts", "inputs": {str(self.header): digest(self.header)}}, metadata)
            self.assertEqual(build.scan_jobs, slots - int(slots >= 3))
        self.assertEqual(build.scan_jobs, slots)
        self.assertFalse(list(self.root.glob("prime-uht-*")))
        return owner, key

    def test_startup_warmup_uses_one_slot_and_keeps_only_the_verified_host(self):
        owner, key = self.prime()
        self.assertEqual(owner.resident.checked_seed, key)
        owner.close.assert_not_called()
        self.assertEqual(self.stock_call.call_count, 1)
        self.assertFalse(self.job.exists())

    def test_startup_rejects_stale_environment_and_bad_receipts(self):
        owner, _ = self.prime(seed="0" * 64)
        owner.close.assert_called_once()
        self.worker.run.assert_not_called()
        self.bad_receipt = True
        owner, _ = self.prime()
        owner.close.assert_called_once()
        self.worker.run.assert_called_once()
        self.assertIsNone(owner.resident.checked_seed)

    def test_startup_leaves_small_budgets_alone(self):
        owner, _ = self.prime(slots=2)
        owner.close.assert_not_called()
        self.worker.run.assert_not_called()

    def test_only_one_read_write_module_with_native_dependencies(self):
        self.assertTrue(ResidentUht.eligible(self.data, self.native))
        self.assertFalse(ResidentUht.eligible(self.data, {}))
        self.assertFalse(ResidentUht.eligible(dict(self.data, UhtPlugins=["export"]), self.native))
        for extra in ({"HasVerse": True}, {"SaveExportedHeaders": True}, {"ModuleDependencies": ["GameScripts"]}):
            items = [dict(self.modules[0], **extra), self.modules[1]]
            self.assertFalse(ResidentUht.eligible(dict(self.data, Modules=items), self.native))

    def test_compare_each_new_seed_and_honor_always_verify(self):
        self.assertEqual(self.attempt(), 0)
        self.assertEqual(self.log.read_text(), "stock")
        self.header.write_bytes(b"edited")
        self.assertEqual(self.attempt(), 0)
        self.assertEqual(self.log.read_text(), "isolated")
        self.assertEqual(self.stock_call.call_count, 1)
        self.engine.write_bytes(b"change")
        self.native[str(self.engine)] = digest(self.engine)
        self.assertEqual(self.attempt(), 0)
        self.assertEqual(self.log.read_text(), "stock")
        self.modules[0]["PublicDefines"] = ["ABI_CHANGED=1"]
        self.assertEqual(self.attempt(), 0)
        self.assertEqual(self.stock_call.call_count, 3)
        self.build.resident_mode = "verify"
        self.assertEqual(self.attempt(), 0)
        self.assertEqual(self.stock_call.call_count, 4)

    def test_disagreement_only_publishes_stock_and_disables_adapter(self):
        self.content = b"wrong"
        self.assertEqual(self.attempt(), 0)
        self.assertEqual(self.result.read_bytes(), b"same registration")
        self.assertEqual(self.owner.disabled_resident, "tool-id")
        self.worker.close.assert_called_once()

    def test_reused_seed_without_current_receipt_never_stages_output(self):
        self.worker.checked_seed = _cache_key(self.data, "tool-id", self.native)
        self.bad_receipt = True
        self.assertIsNone(self.attempt())
        self.assertFalse(self.result.exists())
        self.assertEqual(self.owner.disabled_resident, "tool-id")
        self.stock_call.assert_not_called()

    def test_diagnostic_rebuilds_next_seed_but_io_failure_disables_it(self):
        self.worker.run.side_effect = [1, OSError("no matching build")]
        self.worker.checked_seed = "previous"
        self.assertIsNone(self.attempt())
        self.assertIsNone(self.worker.checked_seed)
        self.assertIsNone(self.owner.disabled_resident)
        self.assertIsNone(self.attempt())
        self.assertEqual(self.owner.disabled_resident, "tool-id")
        self.assertFalse(self.result.exists())

    def test_unrecognized_engine_cannot_be_rewritten(self):
        root = self.root / "engine"
        root.mkdir()
        original = root / "Other.cs"
        original.write_bytes(b"unsupported")
        work = self.root / "stage"
        with self.assertRaisesRegex(OSError, "matching"):
            ResidentUht._stage_sources(root, work)
        self.assertEqual(original.read_bytes(), b"unsupported")
        self.assertEqual(list(root.iterdir()), [original])
