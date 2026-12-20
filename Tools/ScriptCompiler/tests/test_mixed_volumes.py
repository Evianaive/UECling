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


@unittest.skipUnless(sys.platform == "win32", "Win64 managed compiler")
class BinaryByteTests(unittest.TestCase):
    def setUp(self):
        import tempfile
        from BuildIncremental import digest
        from TypedBuildService import BinaryBytes
        context = tempfile.TemporaryDirectory()
        self.addCleanup(context.cleanup)
        self.root = Path(context.name).resolve()
        self.path = self.root / "Editor tool.pcm"
        self.value = bytes(range(256)) * 4096
        self.path.write_bytes(self.value)
        self.cache = BinaryBytes(len(self.value), digest)

    def read(self, expected, hit=False):
        self.cache.begin()
        self.assertEqual(self.cache.read(self.path), hashlib.sha256(expected).hexdigest())
        self.assertEqual(self.cache.hits, int(hit))
        self.assertLessEqual(self.cache.used, self.cache.max_bytes)

    def test_setting_is_bounded_and_off_when_unset(self):
        import os
        from TypedBuildService import comparison_cache
        for setting in (None, "0", " ", "0.5", "-1", "1025", "foo", "9" * 9999):
            with patch.dict(os.environ, {}, clear=False):
                os.environ.pop("UECLING_BYTE_CACHE_MIB", None)
                if setting is not None:
                    os.environ["UECLING_BYTE_CACHE_MIB"] = setting
                self.assertIsNone(comparison_cache())
        with patch.dict(os.environ, {"UECLING_BYTE_CACHE_MIB": "384"}):
            self.assertEqual(comparison_cache().max_bytes, 384 * 1024 * 1024)

    def test_same_size_and_timestamp_edit_or_replacement(self):
        import os
        self.read(self.value)
        self.read(self.value, hit=True)
        original = self.path.stat()
        for k, offset in enumerate((0, self.cache.block - 1, self.cache.block, len(self.value) - 1)):
            with self.subTest(offset=offset):
                changed = self.value[:offset] + b"!" + self.value[offset + 1:]
                tmp = self.root / "replacement.bin"
                (tmp if k % 2 else self.path).write_bytes(changed)
                if k % 2:
                    tmp.replace(self.path)
                os.utime(self.path, ns=(original.st_atime_ns, original.st_mtime_ns))
                self.assertEqual(self.path.stat().st_mtime_ns, original.st_mtime_ns)
                self.read(changed)
                self.read(changed, hit=True)
                self.path.write_bytes(self.value)
                self.read(self.value)

    def test_resize_removal_and_recreation(self):
        self.read(self.value)
        for size in (1, 300 * 1024, 571 * 1024, len(self.value) + 7):
            value = (self.value + b"a" * 7)[:size]
            self.path.write_bytes(value)
            self.read(value)
            self.read(value, 256 * 1024 <= size <= self.cache.max_bytes)
        self.path.unlink()
        self.cache.begin()
        with self.assertRaises(FileNotFoundError):
            self.cache.read(self.path)
        new = b"x" * len(self.value)
        self.path.write_bytes(new)
        self.read(new)
        self.read(new, hit=True)

    def test_locked_or_failed_read_uses_fresh_digest(self):
        self.read(self.value)
        for error in (OSError, MemoryError):
            with patch("TypedBuildService._open_comparison", side_effect=error):
                self.path.write_bytes(self.value[::-1])
                self.read(self.value[::-1])
                self.assertEqual(self.cache.bypassed, 1)
            self.path.write_bytes(self.value)
            self.read(self.value)

    def test_failure_after_reservation_releases_budget(self):
        from unittest.mock import Mock
        broken = Mock()
        broken.read.side_effect = MemoryError
        self.cache.begin()
        with self.assertRaises(MemoryError):
            self.cache._read(self.path, broken, len(self.value))
        self.assertEqual(self.cache.used, 0)
        self.read(self.value)
        self.cache.begin()
        short = Mock()
        short.read.return_value = b""
        self.assertIsNone(self.cache._read(self.path, short, len(self.value)))
        self.assertEqual(self.cache.used, 0)
        self.read(self.value)

    def test_budget_across_concurrent_inputs_and_release(self):
        from concurrent.futures import ThreadPoolExecutor
        files = [self.root / f"Test{i}.pcm" for i in range(3)]
        for path in files:
            path.write_bytes(self.value)
        expected = [hashlib.sha256(self.value).hexdigest()] * len(files)
        for i in range(2):
            self.cache.begin()
            with ThreadPoolExecutor(max_workers=3) as pool:
                self.assertEqual(list(pool.map(self.cache.read, files)), expected)
            self.assertEqual(self.cache.hits, i)
            self.assertEqual(self.cache.bypassed, 2)
            self.assertEqual(self.cache.used, len(self.value))
            self.assertEqual(self.cache.peak, self.cache.used)
        self.cache.begin()
        self.cache.begin()
        self.assertFalse(self.cache.entries)
        self.assertEqual(self.cache.used, 0)
        self.read(self.value)
        self.cache.clear()
        self.assertFalse(self.cache.entries)
        self.assertEqual(self.cache.used, 0)

    def test_journal_hit_does_not_capture_bytes(self):
        from types import SimpleNamespace
        from TypedBuildService import EditorBuild
        known = hashlib.sha256(self.value).hexdigest()
        journal = SimpleNamespace(digest=lambda path, fallback: known)
        job = SimpleNamespace(binary_cache=journal, byte_cache=self.cache, hashes={})
        with patch("TypedBuildService._open_comparison", side_effect=AssertionError("Unexpected read")):
            EditorBuild._prime_binaries(job, [self.path], 2)
        self.assertEqual(job.hashes[str(self.path)], known)
        self.assertEqual(self.cache.used, 0)
        journal.digest = lambda path, fallback: fallback(path)
        for i in range(2):
            self.cache.begin()
            EditorBuild._prime_binaries(job, [self.path], 2)
            self.assertEqual(job.hashes[str(self.path)], known)
            self.assertEqual(self.cache.hits, i)


@unittest.skipUnless(sys.platform == "win32", "Windows public header roots")
class PublicRootTests(unittest.TestCase):
    def setUp(self):
        import tempfile
        import ResolveUeModules
        self.module = ResolveUeModules
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())) / "Public 文件"
        self.name = "Folder/Widget.h"
        self.index = self.index_for(self.module._PARALLEL_ROOTS + 7)
        self.roots = list(self.index.roots)
        self.files = [base / self.name for base in self.roots]
        self.search = NativeSearch()
        self.enterContext(patch("NativeSearch.volume_delta", side_effect=PermissionError))
        self.search.begin()

    def index_for(self, count):
        modules = {}
        for i in range(count):
            path = self.root / ("Plugin" + str(i))
            modules[path.name] = dict(Type="CPlusPlus", Directory=str(path),
                                      PublicIncludePaths=[str(path / "Public")])
        return ModuleIndex(dict(Name="TestEditor", Platform="Win64", Configuration="Development",
                                Modules=modules, Binaries=[]), dict(TargetName="TestEditor", Modules=[]))

    def touch(self, n):
        p = self.files[n]
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text("public", encoding="utf-8")
        return p

    def lookup(self, slots=4, name=None, index=None):
        return self.module._module_owners(index or self.index, [name or self.name], self.search, slots)[0]

    def test_every_untracked_root_even_after_match(self):
        from threading import get_ident
        from collections import Counter
        first = self.touch(0)
        actual = Path.is_file
        calls = []

        def check(path):
            calls.append((path, get_ident()))
            return actual(path)

        with patch.object(Path, "is_file", check):
            self.assertEqual(self.lookup()["header"], str(first))
            self.assertEqual(self.lookup(2)["module"], "Plugin0")
        self.assertEqual(Counter(p for p, _ in calls), Counter(self.files * 2))
        for batch in (calls[:len(self.files)], calls[len(self.files):]):
            self.assertEqual(len({t for p, t in batch}), 2)
            self.assertIn(get_ident(), {t for p, t in batch})
        self.assertFalse(self.search.records)

    def test_duplicate_and_deleted_on_same_request(self):
        last = self.touch(-1)
        self.assertEqual(self.lookup(), self.lookup(1))
        other = self.touch(0)
        for pos in (0, len(self.files) // 2):
            if pos:
                other.unlink()
                other = self.touch(pos)
            with self.assertRaises(ValueError) as original:
                self.lookup(1)
            with self.assertRaisesRegex(ValueError, "Ambiguous UE include") as candidate:
                self.lookup()
            self.assertEqual(str(original.exception), str(candidate.exception))
        last.unlink()
        self.assertEqual(self.lookup()["header"], str(other))
        other.unlink()
        with self.assertRaises(MissingPublicHeader):
            self.lookup()
        self.assertEqual(str(self.touch(-1)), self.lookup()["header"])

    def test_reflected_owner_filters_shared_root(self):
        p = self.touch(-1)
        self.index.roots[p.parent.parent].add("Alias")
        with self.assertRaisesRegex(ValueError, "Ambiguous"):
            self.lookup()
        self.index.headers[p] = "Alias"
        self.assertEqual(self.lookup(), self.lookup(1))
        self.assertEqual((self.lookup()["module"], self.lookup()["uht"]), ("Alias", True))

    def test_no_helper_for_serial_or_short_or_unmanaged(self):
        self.touch(0)
        with patch.object(self.module, "ThreadPoolExecutor", side_effect=AssertionError):
            single = self.lookup(1)
            short = self.index_for(self.module._PARALLEL_ROOTS - 1)
            self.assertEqual(self.lookup(index=short), single)
            self.assertEqual(self.module._module_owners(self.index, [self.name], None, 4), [single])

    def test_complete_and_partial_journal_hit_do_not_start_worker_for_small_tail(self):
        p = self.touch(0)
        found = self.lookup(1)
        drive = self.roots[0].drive
        self.search.records[self.index, self.name] = ({drive: (set(), set())}, found)
        with patch.object(self.module.ThreadPoolExecutor, "submit", side_effect=AssertionError):
            with patch.object(Path, "is_file", side_effect=AssertionError):
                self.assertEqual(self.lookup(), found)
            candidate = self.touch(-1)
            self.index.root_volumes = {drive: self.roots[:-1], "Z:": [self.roots[-1]]}
            with self.assertRaisesRegex(ValueError, "Ambiguous"):
                self.lookup()
            candidate.unlink()
            self.assertEqual(self.lookup()["header"], str(p))
        self.assertEqual((self.search.owners, self.search.partial_owners), (1, 2))

    def test_partial_guard_keeps_large_tail_and_distinguishes_a_miss(self):
        from threading import get_ident
        drive = self.roots[0].drive
        guarded = self.touch(0)
        found = self.lookup(1)
        self.index.root_volumes = {drive: self.roots[:1], "Z:": self.roots[1:]}
        self.search.records[self.index, self.name] = ({drive: (set(), set())}, found)
        unknown = self.touch(-1)
        seen = []
        real = Path.is_file

        def probe(path):
            seen.append((path, get_ident()))
            return real(path)

        with patch.object(Path, "is_file", probe), self.assertRaisesRegex(ValueError, "Ambiguous"):
            self.lookup()
        self.assertNotIn(guarded, {p for p, _ in seen})
        self.assertEqual({p for p, _ in seen}, set(self.files[1:]))
        self.assertEqual(len({t for p, t in seen}), 2)
        guarded.unlink()
        self.search.records[self.index, self.name] = ({drive: (set(), set())}, {})
        self.assertEqual(self.lookup()["header"], str(unknown))
        unknown.unlink()
        with self.assertRaises(MissingPublicHeader):
            self.lookup()

    def test_failures_stay_in_root_order_and_never_become_misses(self):
        self.touch(0)
        errors = {self.files[-1]: "second", self.files[3]: "first"}
        real = Path.is_file

        def check(path):
            if path in errors:
                raise PermissionError(errors[path])
            return real(path)

        with patch.object(Path, "is_file", check):
            for bad in (3, -1):
                for limit in (1, 4):
                    with self.assertRaisesRegex(PermissionError, errors[self.files[bad]]):
                        self.lookup(limit)
                errors.pop(self.files[bad])
        self.assertFalse(self.search.records)
        self.assertEqual(self.lookup(), self.lookup(1))

    def test_unavailable_helper_uses_all_roots_on_caller(self):
        self.touch(-1)
        with patch.object(self.module.ThreadPoolExecutor, "submit", side_effect=RuntimeError):
            self.assertEqual(self.lookup(), self.lookup(1))
            self.touch(0)
            with self.assertRaisesRegex(ValueError, "Ambiguous"):
                self.lookup()
        with patch.object(Path, "is_file", side_effect=AssertionError):
            for invalid in ("../Widget.h", "X:/Widget.h", r"\\share\public\Widget.h"):
                with self.assertRaisesRegex(ValueError, "Unresolved non-module"):
                    self.lookup(name=invalid)
