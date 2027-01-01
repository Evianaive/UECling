"""The service may reuse names only across a continuous local NTFS interval."""
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from HeaderJournal import volume_delta
from NativeSearch import NativeSearch
import ScriptModuleImports
from GenerateHeaderModules import import_library_path
from ResolveUeModules import ModuleIndex
from TypedBuildService import ensure_profile


class NativeSearchTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        self.a, self.b = self.root / "Alpha/Public", self.root / "Beta/Public"
        self.a.mkdir(parents=True)
        self.b.mkdir(parents=True)
        modules = {p.parent.name: dict(Type="CPlusPlus", Directory=str(p.parent),
                    PublicIncludePaths=[str(p)]) for p in (self.a, self.b)}
        self.index = ModuleIndex(dict(Name="SampleEditor", Platform="Win64", Configuration="Development",
                                      Modules=modules, Binaries=[]), dict(TargetName="SampleEditor", Modules=[]))
        self.search = NativeSearch()
        (self.a / "Local").mkdir()
        (self.a / "Local/Header.h").write_text("int a;")

    def lookup(self):
        self.search.begin()
        return self.search.owner(self.index, "Local/Header.h")["module"]

    def test_script_search_reuses_only_the_journalled_prefix(self):
        roots = [self.root / f"Include{i}" for i in range(64)]
        for p in roots:
            p.mkdir()
        names = tuple(f"Field{i}.h" for i in range(8))
        (roots[20] / names[0]).touch()
        (roots[-1] / names[1]).touch()

        def lookup(order=roots, expanded=False):
            self.search.begin()
            for root in roots[:-1]:
                if not self.search.resolved_directory(root, self.b):
                    self.search.remember(root, self.b, [root], "hash", set())
            return ScriptModuleImports._visible_roots(order, names, self.search, expanded=expanded)

        self.assertEqual(lookup()[names[0]], roots[20])
        tracked = bool(self.search.visible)
        (roots[-1] / names[1]).unlink()
        with patch.object(ScriptModuleImports, "_probe", wraps=ScriptModuleImports._probe) as probe:
            self.assertIsNone(lookup()[names[1]])
            self.assertEqual([c.args[0] for c in probe.call_args_list], [roots[-1:] if tracked else roots])
        # Added and removed shadow, negative lookup, and order changes.
        (roots[0] / names[0]).touch()
        (roots[2] / names[2]).touch()
        hit = lookup()
        self.assertEqual((hit[names[0]], hit[names[2]]), (roots[0], roots[2]))
        self.assertEqual(lookup(roots[1:-1] + roots[:1] + roots[-1:])[names[0]], roots[20])
        self.assertEqual(lookup(expanded=True)[names[0]], roots[0])
        (roots[0] / names[0]).unlink()
        with patch("NativeSearch.volume_delta", side_effect=PermissionError):
            self.assertEqual(lookup()[names[0]], roots[20])
        self.search.rollback()
        self.assertFalse(self.search.visible)
        self.assertEqual(lookup()[names[0]], roots[20])

    def test_script_imports_recheck_contents_candidates_and_normal_path(self):
        dll = self.root / "Binaries/Win64/UnrealEditor-Display.dll"
        normal = import_library_path(dll, "Alias")
        alternative = normal.parent.parent / "Display" / normal.name
        alternative.parent.mkdir(parents=True)
        archive = b"!<arch>\n" + dll.name.encode() + b"\0"
        alternative.write_bytes(archive)

        def lookup():
            self.search.begin()
            return import_library_path(dll, "Alias", search=self.search)

        self.assertEqual(lookup(), alternative)
        if self.search.records:
            with patch.object(Path, "iterdir", side_effect=AssertionError("unexpected rescan")):
                self.assertEqual(lookup(), alternative)
        else:
            self.assertEqual(lookup(), alternative)
        alternative.write_bytes(b"wrong")
        with self.assertRaisesRegex(ValueError, "does not identify"):
            lookup()
        alternative.write_bytes(archive)
        competing = alternative.parent.parent / "Third" / normal.name
        competing.parent.mkdir()
        self.assertEqual(lookup(), alternative)
        competing.touch()
        with self.assertRaisesRegex(ValueError, "Ambiguous"):
            lookup()
        competing.unlink()
        self.assertEqual(lookup(), alternative)
        normal.parent.mkdir()
        normal.touch()
        self.assertEqual(lookup(), normal)
        normal.unlink()
        with patch("NativeSearch.volume_delta", side_effect=PermissionError):
            self.assertEqual(lookup(), alternative)
            competing.touch()
            with self.assertRaisesRegex(ValueError, "Ambiguous"):
                lookup()

    def test_new_competing_header_invalidates_negative_result(self):
        self.assertEqual(self.lookup(), "Alpha")
        self.assertEqual(self.lookup(), "Alpha")
        if not self.search.owners:
            self.skipTest("Local journal unavailable")
        (self.b / "Local").mkdir()
        (self.b / "Local/Header.h").write_text("int b;")
        with self.assertRaisesRegex(ValueError, "Ambiguous"):
            self.lookup()

    def test_directory_rename_and_missing_history(self):
        self.assertEqual(self.lookup(), "Alpha")
        (self.a / "Local").rename(self.b / "Local")
        self.assertEqual(self.lookup(), "Beta")
        with patch("NativeSearch.volume_delta", side_effect=PermissionError):
            self.assertEqual(self.lookup(), "Beta")
            self.assertEqual(self.search.owners, 0)
        self.assertEqual(self.lookup(), "Beta")
        self.assertEqual(self.search.owners, 0)

    def test_untracked_project_is_rechecked_for_conflicting_headers(self):
        # Model the engine and project on separate volumes without requiring
        # a second disk, elevated privileges or an enabled change journal.
        self.index.root_volumes = {self.a.drive: [self.a], "project": [self.b]}

        from ResolveUeModules import _public_files
        probed = []

        def record_probes(roots, path, reader):
            roots = list(roots)
            probed.append(roots)
            return _public_files(roots, path, reader)

        def journal(drive, old):
            if drive == "project":
                raise PermissionError
            return (0, 0, self.a.stat().st_dev), (set(), set())

        with patch("NativeSearch.volume_delta", side_effect=journal), \
                patch("ResolveUeModules._public_files", side_effect=record_probes):
            self.assertEqual(self.lookup(), "Alpha")
            self.assertEqual(self.lookup(), "Alpha")
            self.assertEqual(self.search.partial_owners, 1)
            (self.b / "Local").mkdir()
            duplicate = self.b / "Local/Header.h"
            duplicate.write_text("int other;")
            with self.assertRaisesRegex(ValueError, "Ambiguous"):
                self.lookup()
            duplicate.unlink()
            self.assertEqual(self.lookup(), "Alpha")
            self.assertEqual(probed, [[self.a, self.b], [self.b], [self.b], [self.b]])

    def test_inventory_never_skips_an_interval(self):
        folder = self.a / "Local"
        self.search.begin()
        self.assertIsNone(self.search.inventory(self.a, self.b))
        self.search.remember(self.a, self.b, [self.a, folder], "hash", set())
        self.search.begin()
        (folder / "new.h").touch()
        self.search.begin()
        self.assertIsNone(self.search.inventory(self.a, self.b))

    def test_unchanged_size_move_into_tree(self):
        folder = self.a / "Local"
        self.search.begin()
        self.search.inventory(self.a, self.b)
        self.search.remember(self.a, self.b, [self.a, folder], "hash", set())
        (self.b / "Other.h").write_text("int b;")
        (self.b / "Other.h").replace(folder / "Header.h")
        self.search.begin()
        self.assertIsNone(self.search.inventory(self.a, self.b))

    def test_failed_requests_keep_the_last_successful_cursor_and_inventory_together(self):
        search = self.search
        drive = self.a.drive
        key = self.a, self.b
        search.begin()
        search.cursors[drive] = ["vol", 100, 2, 300]
        search.records[key] = ({drive: ({120}, {121})}, ("original", set()))
        search.paths[str(self.a), self.b] = self.a
        for _ in range(3):
            search.begin()
            search.cursors[drive] = ["vol", 100, 2, 500]
            search.records[self.b, self.a] = ({}, ("partial", set()))
            failed = search.epoch
            search.rollback()
            self.assertGreater(search.epoch, failed)
            self.assertNotIn((self.b, self.a), search.records)
        search.begin()
        with patch("NativeSearch.volume_delta", return_value=(["vol", 100, 2, 600], (set(), set()))) as query:
            self.assertEqual(search.resolved_directory(self.a, self.b), self.a)
            query.assert_called_once_with(drive, ["vol", 100, 2, 300])
            self.assertEqual(search.inventory(self.a, self.b)[0], "original")
        search.begin()
        search.cursors[drive] = ["vol", 100, 2, 700]
        search.rollback()
        search.begin()
        # A new header during the failed request is in the interval anchored
        # to the last success. The old inventory must be rejected.
        with patch("NativeSearch.volume_delta", return_value=(["vol", 100, 2, 800], ({130}, {121}))) as query:
            self.assertIsNone(search.resolved_directory(self.a, self.b))
            self.assertIsNone(search.inventory(self.a, self.b))
            query.assert_called_once_with(drive, ["vol", 100, 2, 600])

    def test_missing_journal_forces_new_inventory_and_path_lookup(self):
        with patch("NativeSearch.volume_delta", side_effect=PermissionError):
            for _ in range(2):
                self.search.begin()
                self.assertIsNone(self.search.resolved_directory(self.a, self.b))
                self.assertIsNone(self.search.inventory(self.a, self.b))
                self.search.remember(self.a, self.b, [self.a, self.a / "Local"], "hash", set())
                self.assertFalse(self.search.records)

    def test_only_exact_canonical_directories_are_reused(self):
        # The temp volume may be NTFS without an active (or readable) journal.
        # Check the OS independently so a broken cache cannot skip this assertion.
        try:
            volume_delta(self.a.drive, None)
        except OSError as error:
            self.skipTest(f"No usable local journal: {error}")
        self.search.begin()
        self.search.inventory(self.a, self.b)
        self.search.remember(self.a, self.b, [self.a, self.a / "Local"], "hash", set())
        self.search.begin()
        self.assertEqual(self.search.resolved_directory(self.a, self.b), self.a)
        self.assertIsNone(self.search.resolved_directory(self.a / "Local/..", self.b))
        self.assertIsNone(self.search.resolved_directory(self.a, self.root))
        self.a.rename(self.a.with_name("old"))
        self.a.mkdir()
        self.search.begin()
        self.assertIsNone(self.search.resolved_directory(self.a, self.b))

    def set_up_module_paths(self):
        for module in self.index.modules.values():
            module.update(PublicDefinitions=["LOCAL=42", "SHARED=1"], PublicDependencyModules=[])
        self.search.begin()
        for path in (self.a, self.b):
            self.search.paths[str(path), self.root] = path
            self.search.records[path, self.root] = ({}, ("verified", set()))
        self.search.begin()

    def test_request_shares_only_ordered_verified_roots_and_respects_local_flags(self):
        self.set_up_module_paths()
        first = {"arguments": ["-DLOCAL=17"]}
        second = {"arguments": ["-USHARED"]}
        for node in (first, second):
            self.index.expand(node, ["Alpha", "Beta"], native_search=self.search, cache=self.root)
        self.assertEqual(self.search.expansion_hits, 1)
        self.assertEqual(self.search.expansion_roots, 2)
        self.assertEqual(len(self.search.verified_paths), 2)
        self.assertIn("-DSHARED=1", first["arguments"])
        self.assertNotIn("-DLOCAL=42", first["arguments"])
        self.assertNotIn("-DSHARED=1", second["arguments"])
        self.assertIn("-DLOCAL=42", second["arguments"])
        first["include_dirs"].clear()
        second["arguments"].clear()
        again = {}
        self.index.expand(again, ["Alpha", "Beta"], native_search=self.search, cache=self.root)
        self.assertEqual(again["include_dirs"], [str(self.a), str(self.b)])
        self.assertEqual(again["arguments"].count("-DSHARED=1"), 1)
        self.assertEqual(second["include_dirs"], again["include_dirs"])
        reverse = {}
        self.index.expand(reverse, ["Beta", "Alpha"], native_search=self.search, cache=self.root)
        self.assertEqual(reverse["include_dirs"], [str(self.b), str(self.a)])
        prefilled = {"system_include_dirs": [str(self.a)]}
        self.index.expand(prefilled, ["Alpha", "Beta"], native_search=self.search, cache=self.root)
        self.assertEqual(prefilled["include_dirs"], [str(self.b)])
        self.assertEqual(self.search.expansion_hits, 2)
        self.search.rollback()
        self.assertFalse(self.search.verified_paths)
        self.assertFalse(self.search.expansions)

    def test_changed_cache_and_missing_untracked_directory_are_probed_again(self):
        self.set_up_module_paths()
        self.index.expand({}, ["Alpha"], native_search=self.search, cache=self.root)
        self.index.expand({}, ["Alpha"], native_search=self.search, cache=self.b)
        self.assertEqual(self.search.expansion_hits, 0)
        self.search.begin()
        self.assertFalse(self.search.verified_paths)
        self.assertFalse(self.search.expansions)
        self.search.old_paths.clear()
        self.b.rmdir()
        missing = {}
        self.index.expand(missing, ["Alpha", "Beta"], native_search=self.search, cache=self.root)
        self.assertEqual(missing["include_dirs"], [str(self.a)])
        self.b.mkdir()
        added = {}
        self.index.expand(added, ["Alpha", "Beta"], native_search=self.search, cache=self.root)
        self.assertEqual(added["include_dirs"], [str(self.a), str(self.b)])
        self.assertEqual(self.search.expansion_hits, 0)

    def test_manual_profile_is_read_only(self):
        project = self.root / "Sample.uproject"
        profile = self.root / "Config/UEClingTypedScripts.json"
        profile.parent.mkdir()
        profile.write_bytes(b'{"test":  1}\n')
        self.assertEqual(ensure_profile(project, self.root / "Saved", False), profile)
        self.assertEqual(profile.read_bytes(), b'{"test":  1}\n')
