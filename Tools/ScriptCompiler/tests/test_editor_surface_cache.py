"""One verified Editor generation, with independent per-asset resolution."""
from pathlib import Path
from types import SimpleNamespace
import json
import os
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import digest
from EditorSurfaceCache import DirectoryCache, SurfaceCache
from NativeSearch import NativeSearch


class EditorSurfaceTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.cache = SurfaceCache()
        self.addCleanup(self.cache.close)
        self.directory = self.root / "Public"
        self.directory.mkdir()
        self.header = self.directory / "Value.h"
        self.header.write_bytes(b"123")
        self.pcm = self.root / "cache/pcm/generation/variant/Core-0123.pcm"
        self.pcm.parent.mkdir(parents=True)
        self.pcm.write_bytes(b"pcm")
        self.current = self.pcm.parents[2] / "current.json"
        self.control = self.root / "Command.rsp"
        self.control.write_bytes(b"-g")
        self.search = NativeSearch()
        self.search.begin()
        self.plan = dict(worker="script", target_inputs={"UBT": "A"}, arguments=["-DTEST"])
        self.context = dict(identity="env", pcm=[str(self.pcm)], arguments=["-DCore"])
        self.summary = {"names": ["Core"]}
        self.inventory = {self.directory: "names"}
        self.expected = {str(p): digest(p) for p in (self.pcm, self.header, self.control)}

    def build(self):
        def unchanged(files):
            self.read_inputs.extend(files)
            return all(digest(Path(p)) == value for p, value in files.items())
        self.read_inputs = []
        return SimpleNamespace(native_search=self.search, header_journal=None, hashes={}, binary_paths=set(),
                               use_header_sizes=True, pcm_target="Win64_Editor", inventories=self.inventory,
                               inventory=self.inventory.__getitem__, unchanged=unchanged, report=lambda text: None)

    def seed(self, grouped=False, binaries=()):
        build = self.build()
        build.binary_paths.update(binaries)
        key = self.cache.begin(build, self.plan, self.summary)
        build.hashes.update(self.expected)
        for i in ("map", "obj"):
            path = self.root / i
            path.write_text(json.dumps(dict(lookup_proof="names", inputs=self.expected)))
            build.surface_indexes.add(path)
        self.current.write_text(json.dumps(dict(generation="generation", lookup_proof="names",
                                                inputs=self.expected)))
        if grouped:
            build.header_journal = SimpleNamespace(cursors={self.root.drive: True})
            build.header_cache = SimpleNamespace(current={str(self.header): True})
        self.cache.remember(key, build, self.context)
        self.assertIsNotNone(self.cache.entry)
        return key

    def read(self):
        build = self.build()
        key = self.cache.begin(build, self.plan, self.summary)
        self.cache.ready(key)
        return self.cache.read(key, build)

    def test_flags_target_module_and_script_results_are_isolated(self):
        self.seed()
        hit = self.read()
        self.assertEqual(hit, self.context)
        hit["arguments"].append("-DThisAsset")
        self.assertEqual(self.read(), self.context)
        self.plan["arguments"].append("-DDEBUG")
        self.assertIsNone(self.read())
        self.seed()
        self.plan["target_inputs"]["UBT"] = "B"
        self.assertIsNone(self.read())
        self.seed()
        self.summary["names"].append("UMG")
        self.assertIsNone(self.read())

    def test_unverified_action_and_implicit_pcm_never_qualify(self):
        build = self.build()
        key = self.cache.begin(build, self.plan, self.summary)
        build.surface_proven = False
        self.cache.remember(key, build, self.context)
        self.assertIsNone(self.cache.read(key, build))
        self.seed()
        self.pcm.with_name("Other.pcm").write_bytes(b"other")
        self.assertIsNone(self.read())

    def test_action_and_generation_must_still_be_current(self):
        for path in (self.current, self.root / "map", self.root / "obj"):
            self.seed()
            path.write_bytes(b"changed")
            self.assertIsNone(self.read())
        self.seed()
        self.inventory[self.directory] = "new-shadow"
        self.assertIsNone(self.read())

    def test_library_classification_survives_a_hit_but_not_its_old_contents(self):
        lib = self.root / "Core.lib"
        lib.write_bytes(b"abc")
        self.expected[str(lib)] = digest(lib)
        key = self.seed(binaries=[lib])
        build = self.build()
        build.binary_paths.add(self.root / "worker.exe")
        self.assertEqual(self.cache.read(key, build), self.context)
        self.assertEqual(build.binary_paths, {lib, self.root / "worker.exe"})
        self.assertIn(str(lib), self.read_inputs)
        info = lib.stat()
        lib.write_bytes(b"xyz")
        os.utime(lib, ns=(info.st_atime_ns, info.st_mtime_ns))
        self.assertIsNone(self.read())

    def test_unprivileged_inventory_never_justifies_reusing_bytes(self):
        self.seed()
        self.header.write_bytes(b"456")
        self.assertIsNone(self.read())

    def test_group_rejects_same_size_change_with_restored_timestamp(self):
        key = self.seed(True)
        if not self.cache.pending.result(timeout=10):
            self.skipTest("No complete local NTFS interval")
        self.assertTrue(self.cache.ready(key))
        self.assertEqual(self.read(), self.context)
        self.assertNotIn(str(self.header), self.read_inputs)
        self.assertIn(str(self.pcm), self.read_inputs)
        info = self.header.stat()
        self.header.write_bytes(b"456")
        os.utime(self.header, ns=(info.st_atime_ns, info.st_mtime_ns))
        self.assertIsNone(self.read())

    def test_missing_or_incomplete_group_cannot_use_previous_hashes(self):
        self.seed()
        self.cache.proof = SimpleNamespace(reusable=lambda: {})
        self.cache.headers = {str(self.header): self.expected[str(self.header)]}
        self.assertIsNone(self.read())

    def test_unavailable_background_verifier_uses_normal_checks(self):
        def unavailable(*args):
            raise RuntimeError("thread pool is closing")
        self.cache.executor = SimpleNamespace(submit=unavailable, shutdown=lambda **kw: None)
        self.seed(True)
        self.assertEqual(self.read(), self.context)
        self.assertIn(str(self.header), self.read_inputs)
        self.header.write_bytes(b"456")
        self.assertIsNone(self.read())

    def test_namespace_watch_discards_directory_on_new_shadow(self):
        cache = DirectoryCache()
        self.addCleanup(cache.close)
        key = (self.directory, self.root / "cache")
        self.assertIsNone(cache.lookup(key))
        cache.remember(key, "old", {str(self.header)})
        self.assertEqual(cache.lookup(key), ("old", {str(self.header)}))
        (self.directory / "Shadow.h").write_bytes(b"new")
        self.assertIsNone(cache.lookup(key))
        cache.remember(key, "new", set())
        self.assertEqual(cache.lookup(key), ("new", set()))
        self.directory.rename(self.root / "old")
        self.directory.mkdir()
        self.assertIsNone(cache.lookup(key))

    def test_failed_watches_and_idle_expiry(self):
        def failed(root):
            raise OSError("remote or denied")
        cache = DirectoryCache(failed)
        key = (self.directory, self.root)
        self.assertIsNone(cache.lookup(key))
        cache.remember(key, "no", set())
        self.assertIsNone(cache.lookup(key))
        self.seed()
        self.cache.last_use -= 130
        self.cache.idle()
        self.assertIsNone(self.cache.entry)


if __name__ == "__main__":
    unittest.main()
