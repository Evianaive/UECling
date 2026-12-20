"""The service may reuse names only across a continuous local NTFS interval."""
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from NativeSearch import NativeSearch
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
        self.index.roots_by_drive = {self.a.drive: [self.a], "project": [self.b]}

        def journal(drive, old):
            if drive == "project":
                raise PermissionError
            return (0, 0, self.a.stat().st_dev), (set(), set())

        with patch("NativeSearch.volume_delta", side_effect=journal), \
                patch.object(self.index, "owner_candidates", wraps=self.index.owner_candidates) as probes:
            self.assertEqual(self.lookup(), "Alpha")
            self.assertEqual(self.lookup(), "Alpha")
            self.assertEqual(self.search.owners, 1)
            (self.b / "Local").mkdir()
            duplicate = self.b / "Local/Header.h"
            duplicate.write_text("int other;")
            with self.assertRaisesRegex(ValueError, "Ambiguous"):
                self.lookup()
            duplicate.unlink()
            self.assertEqual(self.lookup(), "Alpha")
            self.assertEqual([call.args[1] for call in probes.call_args_list],
                             [[self.a], [self.b], [self.b], [self.b], [self.b]])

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

    def test_only_exact_canonical_directories_are_reused(self):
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

    def test_manual_profile_is_read_only(self):
        project = self.root / "Sample.uproject"
        profile = self.root / "Config/UEClingTypedScripts.json"
        profile.parent.mkdir()
        profile.write_bytes(b'{"test":  1}\n')
        self.assertEqual(ensure_profile(project, self.root / "Saved", False), profile)
        self.assertEqual(profile.read_bytes(), b'{"test":  1}\n')
