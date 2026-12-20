"""Per-volume proof for a target with journals unavailable on the project drive."""
import hashlib
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from NativeSearch import NativeSearch, UhtHeaders
from ResolveUeModules import MissingPublicHeader, ModuleIndex
import SearchSnapshot


@unittest.skipUnless(sys.platform == "win32", "Win64 volume semantics")
class MixedVolumeTests(unittest.TestCase):
    def setUp(self):
        self.a = Path("X:/Engine/Core/Public")
        self.b = Path("Y:/Project/Gameplay/Public")
        self.name = "Local/Widget.h"
        self.paths = [self.a / self.name, self.b / self.name]
        self.contents = {self.paths[0]: b"one"}
        self.probed = []
        modules = {p.parent.name: dict(Type="CPlusPlus", Directory=str(p.parent), PublicIncludePaths=[str(p)])
                   for p in (self.a, self.b)}
        self.index = ModuleIndex(dict(Name="SampleEditor", Platform="Win64", Configuration="Development",
                                      Modules=modules, Binaries=[]), dict(TargetName="SampleEditor", Modules=[]))
        self.changes = (set(), set())
        self.online = True

        def volume(drive, saved):
            if drive != self.a.drive or not self.online:
                raise OSError("Offline journal")
            return ["vol", 1, 7, 102], self.changes if saved else None

        def exists(path):
            self.probed.append(path)
            return path in self.contents

        def guard(folders):
            drive, = {p.drive for p in folders}
            if drive == self.b.drive:
                raise ValueError("No journal")
            return {drive: ({101}, {201})}

        for p in (patch("NativeSearch.volume_delta", side_effect=volume),
                  patch.object(Path, "is_file", exists),
                  patch.object(NativeSearch, "guard", side_effect=guard),
                  patch.object(Path, "read_bytes", lambda path: self.contents[path])):
            self.addCleanup(p.stop)
            p.start()

        self.search = NativeSearch()
        self.proof = {self.a.drive: ({101}, {201})}
        proof = patch.object(self.search, "_guard_matches", return_value=self.proof)
        self.addCleanup(proof.stop)
        self.mock = proof.start()

    def check(self):
        self.probed.clear()
        self.search.begin()
        return self.search.owner(self.index, self.name)["module"]

    def restart(self):
        cached = SearchSnapshot._encode(self.search, self.b, self.index, "stamp")
        self.search = NativeSearch()
        self.search.begin()
        (self.search.cursors, self.search.records,
         self.search.paths) = SearchSnapshot._decode(cached, None, self.index, "stamp")

    def test_engine_winner_does_not_hide_new_project_header(self):
        self.assertEqual(self.check(), "Core")
        self.assertEqual(self.check(), "Core")
        self.assertEqual(self.probed, self.paths[1:])
        self.assertEqual((self.search.owners, self.search.partial_owners), (0, 1))
        self.restart()
        self.contents[self.paths[1]] = b"two"
        with self.assertRaisesRegex(ValueError, "Ambiguous"):
            self.check()
        self.assertEqual(self.probed, self.paths[1:])

    def test_partial_negative_is_not_an_owner_after_restart(self):
        self.contents = {self.paths[1]: b"two"}
        self.assertEqual(self.check(), "Gameplay")
        self.restart()
        self.assertEqual(self.check(), "Gameplay")
        self.assertEqual(self.probed, self.paths[1:])
        self.contents.clear()
        with self.assertRaises(MissingPublicHeader):
            self.check()

    def test_changed_engine_namespace_rechecks_both_volumes(self):
        self.contents = {self.paths[1]: b"two"}
        self.assertEqual(self.check(), "Gameplay")
        self.contents[self.paths[0]] = b"one"
        self.changes = (set(), {201})
        with self.assertRaisesRegex(ValueError, "Ambiguous"):
            self.check()
        self.assertEqual(self.probed, self.paths)

    def test_journal_failure_discards_partial_hit(self):
        self.assertEqual(self.check(), "Core")
        self.online = False
        self.contents = {self.paths[1]: b"two"}
        self.assertEqual(self.check(), "Gameplay")
        self.assertEqual(self.probed, self.paths)
        self.assertFalse(self.search.records)

    def test_guard_failure_keeps_no_drive_result(self):
        self.mock.side_effect = ValueError("Untracked")
        self.assertEqual(self.check(), "Core")
        self.assertEqual(self.check(), "Core")
        self.assertEqual(self.probed, self.paths)
        self.assertFalse(self.search.records)

    def test_reject_snapshot_that_attributes_winner_to_other_drive(self):
        self.check()
        self.search.records[self.index, self.name][1]["header"] = str(self.paths[1])
        raw = SearchSnapshot._encode(self.search, self.b, self.index, "stamp")
        with self.assertRaisesRegex(ValueError, "Invalid header owner"):
            SearchSnapshot._decode(raw, None, self.index, "stamp")

    def test_reject_snapshot_with_only_negative_results(self):
        self.check()
        self.search.cursors[self.b.drive] = ["other", 2, 3, 44]
        self.search.records[self.index, self.name] = (dict(self.proof, **{self.b.drive: ({301}, {401})}), {})
        raw = SearchSnapshot._encode(self.search, self.b, self.index, "stamp")
        with self.assertRaisesRegex(ValueError, "Missing header owner"):
            SearchSnapshot._decode(raw, None, self.index, "stamp")

    def headers(self):
        self.contents[self.paths[1]] = b"two"
        state = UhtHeaders()
        self.reads = []

        def read(path, expected, volume, tracked):
            self.reads.append(path)
            tracked.add(501)
            return hashlib.sha256(self.contents[path]).hexdigest() == expected

        def directories(folders):
            drive, = {p.drive for p in folders}
            if not state.watch.volume(drive):
                raise ValueError("No journal")
            return {drive: ({101}, {201})}

        state.watch.guard = directories
        state._read = read
        expected = {str(k): hashlib.sha256(v).hexdigest() for k, v in self.contents.items()}
        self.assertTrue(state.verify(expected))
        self.assertEqual(state.reusable(), {str(self.paths[0]): expected[str(self.paths[0])]})
        return state, expected

    def test_unjournaled_uht_input_is_always_checked(self):
        state, expected = self.headers()
        self.assertTrue(state.verify(expected))
        self.assertEqual(self.reads, self.paths[:1])
        self.contents[self.paths[1]] = b"old"
        self.assertFalse(state.verify(expected))
        self.assertFalse(state.reusable())

    def test_changed_native_uht_input_drops_group(self):
        state, expected = self.headers()
        self.changes = ({501}, set())
        self.contents[self.paths[0]] = b"new"
        self.assertFalse(state.verify(expected))
        self.assertFalse(state.reusable())

    def test_changed_header_set_expires_old_batch(self):
        state, expected = self.headers()
        key = str(self.paths[1])
        self.assertTrue(state.verify({key: expected[key]}))
        self.assertFalse(state.reusable())

    def test_change_during_other_volume_read_is_rechecked(self):
        state, expected = self.headers()

        def change(path):
            if path == self.paths[1]:
                self.contents[self.paths[0]] = b"new"
                self.changes = ({501}, set())
            return self.contents[path]

        with patch.object(Path, "read_bytes", change):
            self.assertFalse(state.verify(expected))
        self.assertFalse(state.reusable())
