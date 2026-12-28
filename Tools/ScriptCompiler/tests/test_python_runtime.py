"""Win64 compatibility with the Python shipped in UE 5.8 and UE 5.9."""
from pathlib import Path
import os
import stat
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
from BuildIncremental import Build
from ScriptSourceRoot import is_junction, source_folder


class PythonRuntimeTests(unittest.TestCase):
    def test_direntry_before_312_reads_the_link_itself(self):
        class Entry:
            def stat(self, *, follow_symlinks):
                if follow_symlinks:
                    raise AssertionError("Do not follow a junction")
                return SimpleNamespace(st_reparse_tag=self.tag)

        entry = Entry()
        for entry.tag in [0, stat.IO_REPARSE_TAG_MOUNT_POINT, stat.IO_REPARSE_TAG_SYMLINK]:
            self.assertEqual(is_junction(entry), entry.tag == stat.IO_REPARSE_TAG_MOUNT_POINT)

    def test_missing_folder_and_regular_nested_inventory(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            self.assertEqual(source_folder(root), Path("Scripts"))
            nested = root / "Includes/Sub"
            nested.mkdir(parents=True)
            header = nested / "Example.h"
            header.write_bytes(b"struct FExample {};")
            build = Build(root / "plan.json", dict(version=1, worker="unused.exe", cache="cache"), None, print)
            build.inventory(nested.parent)
            self.assertIn(str(header), build.regular_files)

    def test_existing_junction_is_not_traversed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            directory = root / "Includes"
            target = root / "Actual"
            target.mkdir()
            directory.mkdir()
            link = directory / "Linked"
            # Both paths are owned by this temporary fixture, even on failure.
            import _winapi
            _winapi.CreateJunction(str(target), str(link))
            try:
                self.assertTrue(is_junction(link))
                with self.assertRaisesRegex(ValueError, "Link in Script Source Directory"):
                    source_folder(root, "Includes/Linked")
                build = Build(root / "plan.json", dict(version=1, worker="unused.exe", cache="cache"), None, print)
                with self.assertRaisesRegex(ValueError, "Use a real directory"):
                    build.inventory(directory)
            finally:
                os.rmdir(link)

    def test_notebook_startup_banner_is_opt_in(self):
        for announce in (False, True):
            args = [sys.executable, "-E", "-S", "-B", "-u", "-X", "utf8",
                    str(TOOLS / "BuildIncremental.py"), "--notebook-server"]
            if announce:
                args.append("--announce-ready")
            result = subprocess.run(args, check=True, input="", capture_output=True, text=True, timeout=10)
            self.assertEqual(result.stdout.strip(), "UECLING_NOTEBOOK_READY" if announce else "")
