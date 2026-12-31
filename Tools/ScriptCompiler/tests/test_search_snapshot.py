"""Only reuse a namespace after proving continuity, including searches that previously missed."""
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import Build
from NativeSearch import NativeSearch
from ResolveUeModules import ModuleIndex
import SearchSnapshot as disk


class SearchSnapshotTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.cache = self.root / "Project" / "Saved" / "Actions"
        self.cache.mkdir(parents=True)
        self.snapshot = self.cache / disk.NAME
        self.a, self.b = self.root / "Alpha/Public", self.root / "Beta/Public"
        self.file = self.a / "Local/Widget.h"
        self.file.parent.mkdir(parents=True)
        self.file.write_bytes(b"int a;")
        self.b.mkdir(parents=True)
        self.messages = []
        self.index = self.module_index()
        source = patch.object(disk, "target_index", side_effect=lambda *_: self.index)
        self.addCleanup(source.stop)
        source.start()

    def module_index(self):
        modules = {p.parent.name: dict(Type="CPlusPlus", Directory=str(p.parent), PublicIncludePaths=[str(p)])
                   for p in (self.a, self.b)}
        return ModuleIndex(dict(Name="SampleEditor", Platform="Win64", Configuration="Development",
                                Modules=modules, Binaries=[]), dict(TargetName="SampleEditor", Modules=[]))

    def build(self, *, stamp="original", search=None, prefetch=False):
        obj = Build.__new__(Build)
        obj.cache = self.cache
        obj.directory = self.root / "Project"
        obj.hashes = {"UBT": stamp, "UHT": "target"}
        obj.target_exports = dict(obj.hashes)
        obj.inventories, obj.regular_files = {}, set()
        obj.header_journal = None
        obj.native_search = search or NativeSearch()
        obj.report = self.messages.append
        if prefetch:
            disk.prefetch(obj, {}, obj.native_search)
            return obj
        obj.native_search.begin()
        disk.resume(obj, {})
        return obj

    def query(self, build):
        value = build.native_search.owner(self.index, "Local/Widget.h")
        return value["module"], build.inventory(self.a), build.inventory(self.b)

    def seed(self):
        job = self.build()
        first = self.query(job)
        disk.save(job, {})
        if not self.snapshot.is_file():
            self.skipTest("Requires local NTFS journal access")
        self.index = self.module_index()
        return first

    def test_cold_to_warm_then_no_rewrite_on_continuous_edits(self):
        expected = self.seed()
        current = self.build()
        with patch.object(self.index, "owner", side_effect=AssertionError("unnecessary owner lookup")), \
                patch("os.scandir", side_effect=AssertionError("unnecessary directory walk")):
            self.assertEqual(self.query(current), expected)
        self.assertIn(str(self.file), current.regular_files)
        self.assertEqual((current.native_search.roots, current.native_search.owners), (2, 1))
        with patch.object(disk, "_encode", side_effect=AssertionError("unchanged restart wrote a checkpoint")):
            disk.save(current, {})
        again = self.build(search=current.native_search)
        self.assertEqual(self.query(again), expected)
        with patch.object(disk, "_encode", side_effect=AssertionError("unnecessary write")):
            disk.save(again, {})

    def test_prefetch_only_decodes_once_but_still_checks_the_next_interval(self):
        expected = self.seed()
        search = self.build(prefetch=True).native_search
        self.assertEqual((search.epoch, search.records, search.cursors), (0, {}, {}))
        with patch.object(disk, "_decode", side_effect=AssertionError("decoded the same snapshot twice")):
            current = self.build(search=search)
        self.assertIsNone(search.prefetched_snapshot)
        self.assertEqual(self.query(current), expected)
        self.assertIn("Reused prefetched directory candidates", self.messages)
        self.assertEqual((search.roots, search.owners), (2, 1))

    def test_prefetch_does_not_hide_competing_header_added_before_request(self):
        self.seed()
        search = self.build(prefetch=True).native_search
        (self.b / "Local").mkdir()
        (self.b / "Local/Widget.h").write_bytes(b"new owner")
        with self.assertRaisesRegex(ValueError, "Ambiguous"):
            self.query(self.build(search=search))

    def test_prefetch_rechecks_export_index_and_raw_bytes(self):
        self.seed()
        for mismatch in ("export", "index", "file"):
            with self.subTest(mismatch=mismatch):
                search = self.build(prefetch=True).native_search
                if mismatch == "index":
                    self.index = self.module_index()
                if mismatch == "file":
                    self.snapshot.write_bytes(self.snapshot.read_bytes()[:-1])
                with patch.object(disk, "_decode", wraps=disk._decode) as decode:
                    current = self.build(stamp="updated" if mismatch == "export" else "original", search=search)
                    decode.assert_called_once()
                self.assertIsNone(search.prefetched_snapshot)
                if mismatch != "index":
                    self.assertFalse(search.old)
                self.assertEqual(self.query(current)[0], "Alpha")

    def test_prefetch_without_journal_continuity_must_rescan(self):
        expected = self.seed()
        search = self.build(prefetch=True).native_search
        with patch("NativeSearch.volume_delta", side_effect=OSError("journal replaced")):
            self.assertEqual(self.query(self.build(search=search)), expected)
        self.assertEqual((search.scans, search.owners), (2, 0))

    def test_checkpoint_refreshes_before_the_log_budget_expires(self):
        self.seed()
        current = self.build()
        self.query(current)
        drive = self.a.drive
        prior = current.native_search.saved_cursors
        prior[drive] = prior[drive][:3] + [current.native_search.cursors[drive][3] - disk.MAX_INTERVAL // 2]
        with patch.object(disk, "_encode", wraps=disk._encode) as encode:
            disk.save(current, {})
            encode.assert_called_once()
        self.assertEqual(current.native_search.saved_cursors, current.native_search.cursors)

    def test_offline_competing_header_is_ambiguous(self):
        self.seed()
        (self.b / "Local").mkdir()
        competing = self.b / "Local/Widget.h"
        competing.write_bytes(b"int x;")
        failed = self.build()
        with self.assertRaisesRegex(ValueError, "Ambiguous"):
            self.query(failed)
        failed.native_search.rollback()
        with self.assertRaisesRegex(ValueError, "Ambiguous"):
            self.query(self.build(search=failed.native_search))
        with self.assertRaisesRegex(ValueError, "Ambiguous"):
            self.query(self.build())
        self.file.unlink()
        self.assertEqual(self.query(self.build())[0], "Beta")

    def test_directory_swap_invalidates_only_affected_inventory(self):
        expected = self.seed()
        self.a.rename(self.root / "Archive")
        self.file.parent.mkdir(parents=True)
        self.file.write_bytes(b"int c;")
        (self.a / "Extra.h").touch()
        new = self.build()
        found = self.query(new)
        self.assertNotEqual(found[1], expected[1])
        self.assertEqual(found[2], expected[2])
        self.assertEqual(new.native_search.scans, 1)
        disk.save(new, {})
        self.assertEqual(self.query(self.build()), found)

    def test_equal_size_equal_time_edit_still_rechecks_header_contents(self):
        expected = self.seed()
        mark = self.file.stat().st_mtime_ns
        self.file.write_bytes(b"int z;")
        os.utime(self.file, ns=(mark, mark))
        job = self.build()
        self.assertEqual(self.query(job), expected)
        job.binary_cache = job.header_cache = None
        self.assertFalse(job.unchanged({str(self.file): hashlib.sha256(b"int a;").hexdigest()}))

    def test_missing_interval_and_rejected_target_reenumerate(self):
        expected = self.seed()
        for key, effect in (("new export", None), ("original", OSError("offline gap"))):
            current = self.build(stamp=key)
            with patch("NativeSearch.volume_delta", side_effect=effect, return_value=(None, None)):
                self.assertEqual(self.query(current), expected)
            self.assertEqual((current.native_search.scans, current.native_search.owners), (2, 0))
        self.assertTrue(any("target changed" in s for s in self.messages))

    def test_reject_damaged_state_without_partial_import(self):
        expected = self.seed()
        data = self.snapshot.read_bytes()
        stamp, cursors, roots, owners = json.loads(data[32:])
        broken = json.dumps([stamp, cursors, roots, owners + [["bad", {}, {}]]]).encode()
        for payload in (data[:-1], bytes(32) + data[32:], b"{", hashlib.sha256(broken).digest() + broken):
            self.snapshot.write_bytes(payload)
            current = self.build()
            self.assertFalse(current.native_search.old)
            self.assertFalse(current.native_search.old_paths)
            self.assertFalse(current.native_search.cursors)
            self.assertEqual(self.query(current), expected)
            self.assertEqual(current.native_search.scans, 2)

    def test_quota_and_write_fault_keep_previous_snapshot(self):
        self.seed()
        saved = self.snapshot.read_bytes()
        for policy in (patch.object(disk, "MAX_FILES", 0), patch.object(disk, "MAX_KEYS", 0),
                       patch.object(disk, "MAX_IDS", 0), patch.object(disk, "MAX_BYTES", 8),
                       patch.object(Path, "replace", side_effect=OSError("busy"))):
            job = self.build()
            self.query(job)
            job.native_search.saved_cursors = {}
            with policy:
                disk.save(job, {})
            self.assertEqual(self.snapshot.read_bytes(), saved)

    def test_no_journal_never_creates_an_unchecked_snapshot(self):
        with patch("NativeSearch.volume_delta", return_value=(None, None)):
            job = self.build()
            self.assertEqual(self.query(job)[0], "Alpha")
            disk.save(job, {})
        self.assertFalse(self.snapshot.exists())
