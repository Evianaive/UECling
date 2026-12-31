"""No-journal behavior of the Win64 service, using private files only."""
import hashlib
import mmap
import os
from pathlib import Path
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
if os.name == "nt":
    from BinaryReadSession import BinaryReadSession
    from BinaryUsn import BinaryUsnCache


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


@unittest.skipUnless(os.name == "nt", "NTFS read notifications require Windows")
class BinarySessionTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.path = self.root / "Module.pcm"
        self.path.write_bytes(b"first")
        self.cache = self.enterContext(BinaryReadSession(limit=2, minimum=1))
        self.enterContext(patch("BinaryUsn.stamp", side_effect=OSError("USN unavailable")))

    def lookup(self, path=None):
        path = path or self.path
        cache = BinaryUsnCache(self.root / "binary.json", session=self.cache)
        value = cache.digest(path, digest)
        self.assertEqual(cache.current, {})  # Session proof is never persisted.
        self.assertEqual(value, digest(path))
        return value

    def warm(self):
        self.lookup()
        if not self.cache.active:
            self.skipTest("Local NTFS read notifications unavailable")
        self.lookup()
        self.assertEqual(self.cache.hits, 1)

    def test_same_size_and_time_edits_replacements_and_recreation(self):
        self.warm()
        old = self.path.stat()
        self.path.write_bytes(b"other")
        os.utime(self.path, ns=(old.st_atime_ns, old.st_mtime_ns))
        self.lookup()
        new = self.root / "new"
        new.write_bytes(b"third")
        os.utime(new, ns=(old.st_atime_ns, old.st_mtime_ns))
        new.replace(self.path)
        self.lookup()
        self.path.unlink()
        self.path.write_bytes(b"again")
        os.utime(self.path, ns=(old.st_atime_ns, old.st_mtime_ns))
        self.lookup()
        self.assertEqual(self.cache.hits, 1)

    def test_hard_link_and_mapped_write(self):
        self.warm()
        alias = self.root / "alias"
        alias.hardlink_to(self.path)
        alias.write_bytes(b"other")
        self.lookup()
        with self.path.open("r+b") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_WRITE) as data:
            data[:] = b"third"
            self.lookup()
            data[:] = b"again"
            self.lookup()
        self.lookup()
        self.assertEqual(self.cache.hits, 1)

    def test_denied_notification_never_reuses_a_stamp(self):
        with patch("BinaryReadSession._ReadHandle", side_effect=OSError("unavailable")):
            self.lookup()
            self.path.write_bytes(b"other")
            self.lookup()
            self.assertFalse(self.cache.active)

    def test_excludes_sources_and_does_not_keep_files_open_after_idle(self):
        self.warm()
        for name in ("Sample.h", "Sample.cpp", "Game.dll", "Something.lib"):
            path = self.root / name
            path.write_bytes(b"hello")
            self.lookup(path)
        self.assertEqual(len(self.cache.active), 1)
        for index in range(5):
            path = self.root / f"{index}.pcm"
            path.write_bytes(b"hello")
            self.lookup(path)
            self.assertLessEqual(len(self.cache.active), 2)
        self.cache.last_use -= 121.
        self.cache.idle()
        self.assertFalse(self.cache.active)
        self.assertFalse(any(t.name == "UECling binary read" for t in threading.enumerate()))

    def test_broken_notification_alone_invalidates_equal_identity(self):
        self.warm()
        # Even a notification followed by a byte-for-byte rollback is a miss.
        before = self.cache.active[str(self.path)]
        self.path.write_bytes(b"first")
        self.assertFalse(before.valid())
        with patch("BinaryReadSession._identity", return_value=before.identity):
            self.lookup()
        self.assertEqual(self.cache.hits, 1)

    def test_cancellation_race_releases_all_handles(self):
        self.warm()
        with patch("BinaryReadSession.kernel.CancelIoEx", return_value=False):
            self.cache.close()
        self.path.rename(self.path.with_suffix(".old"))
        self.assertFalse(any(t.name == "UECling binary read" for t in threading.enumerate()))

    def test_service_binary_allowlist_and_fresh_session(self):
        for name in ("UEClingScriptCompiler.exe", "UEClingFileCompileCloneWorker.exe", "clangCppInterOp.dll"):
            binary = self.root / name
            binary.write_bytes(b"tools")
            self.lookup(binary)
            if not self.cache.active:
                self.skipTest("Local NTFS read notifications unavailable")
            before = self.cache.hits
            self.lookup(binary)
            self.assertEqual(self.cache.hits, before + 1)
            self.cache.close()
            self.lookup(binary)
            self.assertEqual(self.cache.hits, before + 1)
