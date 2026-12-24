"""Register reflection only from the native and script inputs actually read by UHT."""
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildTypedScripts import TypedBuild
from NativeSearch import NativeSearch, UhtHeaders
from NativeUht import (_check_reads, _host_pass, _locked_inputs,
                       _native_headers, native_matches)
from NativeUhtPlan import FIELDS


class UhtInputTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        self.header = self.root / "Native" / "Data.h"
        self.header.parent.mkdir()
        self.header.write_bytes(b"int a;")
        self.plan = self.root / "Script.uhtmanifest"
        self.plan.write_bytes(b"{}")
        self.receipt = self.plan.with_suffix(".reads.json")
        self.expected = {str(self.header): hashlib.sha256(b"int a;").hexdigest()}

    def change(self):
        stamp = self.header.stat().st_mtime_ns
        self.header.write_bytes(b"int b;")
        os.utime(self.header, ns=(stamp, stamp))

    def test_manifest_headers_include_private_and_internal_once(self):
        paths = [self.root / (field + ".h") for field in FIELDS]
        module = {k: [str(p)] for k, p in zip(FIELDS, paths)}
        module["SaveExportedHeaders"] = False
        self.assertEqual(_native_headers([module, module]), paths)
        with self.assertRaisesRegex(ValueError, "read-only"):
            _native_headers([dict(module, SaveExportedHeaders=True)])
        with self.assertRaisesRegex(ValueError, "absolute"):
            _native_headers([dict(module, InternalHeaders=["relative.h"])])

    def test_require_actual_reads_of_headers_and_manifest(self):
        expected = dict(self.expected)
        expected[str(self.plan)] = hashlib.sha256(b"{}").hexdigest()
        with self.assertRaisesRegex(ValueError, "complete"):
            _check_reads(self.plan, expected)
        for invalid in (b"[", b"null", b"[]", b'{"x":false}'):
            self.receipt.write_bytes(invalid)
            with self.assertRaisesRegex(ValueError, "complete"):
                _check_reads(self.plan, expected)
        for bad in (self.expected, dict(expected, other="0"), {str(self.plan): "1"}, {}):
            self.receipt.write_text(json.dumps(bad))
            with self.assertRaisesRegex(ValueError, "different input"):
                _check_reads(self.plan, expected)
        self.receipt.write_text(json.dumps({k: v.upper() for k, v in expected.items()}))
        _check_reads(self.plan, expected)
        self.assertFalse(self.receipt.exists())

    def test_cached_receipt_cannot_cover_script_or_unknown_header(self):
        script = str(self.root / "Script.h")
        expected = dict(self.expected, **{script: "abc"})
        cache = self.plan.with_suffix(".cached.json")
        for name in (script, "unverified.h"):
            self.receipt.write_text(json.dumps(expected))
            cache.write_text(json.dumps([name]))
            with self.assertRaisesRegex(ValueError, "unverified header"):
                _check_reads(self.plan, expected, self.expected)
        cache.write_text(json.dumps([str(self.header)]))
        self.receipt.write_text(json.dumps({script: "abc", str(self.header): "wrong"}))
        with self.assertRaisesRegex(ValueError, "different input"):
            _check_reads(self.plan, expected, self.expected)
        self.receipt.write_text(json.dumps({script: "abc"}))
        self.assertEqual(_check_reads(self.plan, expected, self.expected), 1)

    @unittest.skipUnless(sys.platform == "win32", "Archive locks require Windows")
    def test_native_archive_rechecks_closure_and_bytes_even_if_timestamp_is_restored(self):
        build = SimpleNamespace(cache=self.root, report=lambda line: None)
        modes = []
        data = {"Modules": [{"Name": "Native", "OutputDirectory": str(self.header.parent)},
                            {"Name": "Script", "OutputDirectory": str(self.root/"uht")}],
                "TargetSettings": {}, "ExternalDependenciesFile": "ephemeral"}
        def run(*args):
            manifest = json.loads(self.plan.read_bytes())
            native, script = manifest["Modules"]
            self.assertEqual(script, data["Modules"][1])
            path = Path(native["OutputDirectory"]) / ".inputcache.data"
            self.assertNotEqual(path.parent, self.header.parent)
            reading = manifest["TargetSettings"]["EnableInputCacheRead"]
            self.assertNotEqual(reading, manifest["TargetSettings"]["EnableInputCacheWrite"])
            modes.append(reading)
            if reading:
                with self.assertRaises(PermissionError):
                    path.write_bytes(b"changed")
            else:
                path.write_bytes(b"cache")
            reads = {str(self.plan): hashlib.sha256(self.plan.read_bytes()).hexdigest()}
            if not reading:
                reads[str(self.header)] = hashlib.sha256(self.header.read_bytes()).hexdigest()
            self.receipt.write_text(json.dumps(reads))
            self.plan.with_suffix(".cached.json").write_text(json.dumps([str(self.header)] if reading else []))
            return 0
        host = SimpleNamespace(run=run, native_inputs=None)
        def invoke(stamp="A"):
            observed = {str(self.header): hashlib.sha256(self.header.read_bytes()).hexdigest()}
            self.assertEqual(_host_pass(build, host, None, None, None, self.plan, stamp, None,
                                        data, observed.copy(), observed), 0)
            self.assertEqual(list(self.root.glob("uht-*")), [])
        with patch.dict(os.environ, UECLING_UHT_INPUT_CACHE="1"):
            invoke()
            invoke()
            key, ((digest, _),) = host.native_inputs
            host.native_inputs = key, ((digest, b"wrong"),)
            invoke()
            self.change()
            invoke()
            invoke("B")
            data["Modules"][0]["PublicDefines"] = ["WITH_EDITOR=1"]
            invoke("B")
            invoke("B")
        self.assertEqual(modes, [False, True, False, False, False, False, True])

    def test_missing_journal_and_standalone_reread_contents(self):
        for search in (None, NativeSearch()):
            build = SimpleNamespace(native_search=search, target_exports={}, native_uht_headers=self.expected)
            self.header.write_bytes(b"int a;")
            with patch("NativeSearch.volume_delta", return_value=(None, None)):
                self.assertTrue(native_matches(build, self.expected))
                self.change()
                self.assertFalse(native_matches(build, self.expected))
                with self.assertRaisesRegex(ValueError, "native UHT header changed"):
                    TypedBuild.inputs_changed(build, {})
                if search:
                    self.assertFalse(search.uht_headers().reusable())

    def test_ubt_fallback_excludes_writers_and_releases_handles(self):
        with self.assertRaisesRegex(RuntimeError, "abort"):
            with _locked_inputs(self.expected):
                self.assertEqual(self.header.read_bytes(), b"int a;")
                with self.assertRaises(PermissionError):
                    with self.header.open("r+b"):
                        self.fail("write access granted")
                raise RuntimeError("abort")
        with self.assertRaisesRegex(ValueError, "input changed"):
            with _locked_inputs({**self.expected, str(self.plan): "bad"}):
                self.fail("unexpected UBT call")
        with self.header.open("r+b"):
            with self.assertRaisesRegex(ValueError, "read-only input"):
                with _locked_inputs(self.expected):
                    self.fail("an existing writer escaped detection")
        self.change()

    def test_rollback_drops_batch(self):
        search = NativeSearch()
        search.begin()
        old = search.uht_headers()
        self.assertTrue(old.verify(self.expected))
        search.rollback()
        self.assertIsNot(old, search.uht_headers())
        self.assertFalse(search.uht_headers().reusable())

    def test_rollback_rechecks_the_last_successful_uht_interval(self):
        drive = self.header.drive
        cursor = ["vol", 100, 2, 300]
        guard = {drive: ({7}, {8})}
        for delta in ((set(), set()), ({7}, set()), (set(), {8}), None):
            with self.subTest(delta=delta):
                search = NativeSearch()
                search.begin()
                watch = search.uht_headers().watch
                watch.cursors[drive] = cursor
                watch.records[drive] = (guard, self.expected)
                # Two failed requests observe later cursors and different
                # inputs. Neither may advance the last successful interval.
                for next_usn in (400, 500):
                    search.begin()
                    failed = search.uht_headers().watch
                    failed.cursors[drive] = ["vol", 100, 2, next_usn]
                    failed.records.clear()
                    failed.records[drive] = (guard, {str(self.header): "unverified"})
                    search.rollback()
                search.begin()
                with patch("NativeSearch.volume_delta", return_value=(["vol", 100, 2, 600], delta)) as query:
                    expected = self.expected if delta == (set(), set()) else {}
                    self.assertEqual(search.uht_headers().reusable(), expected)
                    query.assert_called_once_with(drive, cursor)

    def test_live_rollback_cannot_hide_an_edit_during_a_failed_build(self):
        search = NativeSearch()
        search.begin()
        self.assertTrue(search.uht_headers().verify(self.expected))
        if not search.uht_headers().reusable():
            self.skipTest("No continuous NTFS journal")
        search.begin()
        self.assertEqual(search.uht_headers().reusable(), self.expected)
        self.change()
        self.assertFalse(search.uht_headers().verify(self.expected))
        search.rollback()
        search.begin()
        self.assertFalse(search.uht_headers().reusable())
        self.assertFalse(search.uht_headers().verify(self.expected))

    def test_live_journal_rejects_replacement_and_directory_move(self):
        guard = UhtHeaders()
        self.assertTrue(guard.verify(self.expected))
        if not guard.reusable():
            self.skipTest("No continuous NTFS journal")
        self.change()
        self.assertFalse(guard.verify(self.expected))
        self.header.write_bytes(b"int a;")
        self.assertTrue(guard.verify(self.expected))
        new = self.root / "New.h"
        new.write_bytes(b"int c;")
        new.replace(self.header)
        self.assertFalse(guard.verify(self.expected))
        self.header.write_bytes(b"int a;")
        self.assertTrue(guard.verify(self.expected))
        self.header.parent.rename(self.root / "Old")
        self.header.parent.mkdir()
        self.header.write_bytes(b"int b;")
        self.assertFalse(guard.verify(self.expected))

    def test_untracked_inputs_never_seed_journal(self):
        guard = UhtHeaders()
        with self.header.open("r+b"):
            self.assertTrue(guard.verify(self.expected))
            self.assertFalse(guard.reusable())
        os.link(self.header, self.root / "Alias.h")
        self.assertTrue(guard.verify(self.expected))
        self.assertFalse(guard.reusable())

    def test_change_during_verification_and_gap(self):
        guard = UhtHeaders()
        read = guard._read
        seen = []

        def swap(*args):
            ok = read(*args)
            seen.append(ok)
            self.change()
            return ok

        with patch.object(guard, "_read", side_effect=swap):
            current = guard.verify(self.expected)
        if not seen:
            self.skipTest("A local NTFS journal is required to exercise guarded reading")
        self.assertFalse(current)
        self.header.write_bytes(b"int a;")
        self.assertTrue(guard.verify(self.expected))
        with patch("NativeSearch.volume_delta", side_effect=OSError("gap")):
            self.change()
            self.assertFalse(guard.verify(self.expected))
            self.assertFalse(guard.reusable())
