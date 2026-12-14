"""Offline and discontinuous NTFS journal validation."""
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import HeaderJournal as hj
from BuildIncremental import Build, digest, write_json


def record(usn, ref, parent=42, reason=1, version=2):
    return struct.pack("<IHHQQqqI20x", 64, version, 0, ref, parent, usn, 0, reason)


def page(cursor, *records):
    return struct.pack("<q", cursor) + b"".join(records)


class JournalTests(unittest.TestCase):
    def test_batched_stats_respect_journal_changes_and_file_identity(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp).resolve()
            files = [base / f"H{i}.h" for i in range(129)]
            # The first path was modified offline with identical size and mtime.
            # The other exceptional inputs disappeared, changed size, or became links.
            parent = base.stat()
            cache = SimpleNamespace(path=base / "index.json", current={}, previous={})
            for i, path in enumerate(files):
                cache.previous[str(path)] = [[1, 2, 100 + i, 5, 8, 9], "f" * 64]
            cursor = [1, 2, parent.st_dev, 900]
            with patch("HeaderJournal.volume_delta", return_value=(cursor, ({100}, set()))):
                journal = hj.HeaderJournal(cache, [base])
            journal.previous_parents[str(base)] = [parent.st_dev, parent.st_ino]

            def metadata(name, *, follow_symlinks):
                self.assertFalse(follow_symlinks)
                if name == str(files[1]):
                    raise FileNotFoundError
                return SimpleNamespace(st_size=7 if name == str(files[2]) else 8,
                                       st_mtime_ns=9, st_reparse_tag=int(name == str(files[3])))

            names = list(map(str, files))
            with patch("HeaderJournal.os.stat", side_effect=metadata) as stat:
                journal.observe_many(names[:95])
                stat.assert_not_called()
                journal.observe_many(names)
                self.assertCountEqual((c.args[0] for c in stat.call_args_list), names)
            self.assertIn(names[0], journal.guarded)
            for path in files[:4]:
                self.assertIsNone(journal.reuse(path))
            for path in files[4:]:
                self.assertEqual(journal.reuse(path), "f" * 64)
            self.assertEqual(set(cache.current), set(names[4:]))

    def test_multi_page_boundary_and_directory_changes(self):
        reads = [page(256, record(128, 1), record(192, 2, reason=0x2000)),
                 page(384, record(256, 3), record(320, 4))]
        with patch("HeaderJournal.read_page", side_effect=reads) as reader:
            self.assertEqual(hj.changes(None, 7, 128, 320), ({1, 2, 3}, {42}))
            self.assertEqual([call.args[2] for call in reader.call_args_list], [128, 256])
        self.assertEqual(hj.changes(None, 7, 320, 320), (set(), set()))

    def test_reject_incomplete_unknown_or_unbounded_journal(self):
        for raw in [b"bad", page(128), page(256), page(256, record(128, 1, version=3)),
                    page(256, record(128, 1)[:-1]), page(256, record(127, 1)),
                    page(256, record(200, 1), record(150, 2)), page(256, record(256, 1))]:
            with self.subTest(raw=raw), patch("HeaderJournal.read_page", return_value=raw):
                with self.assertRaises((ValueError, struct.error)):
                    hj.changes(None, 7, 128, 256)
        for start in [0, 8, hj.MAX_INTERVAL+32]:
            with self.assertRaises(ValueError):
                hj.changes(None, 7, start, hj.MAX_INTERVAL+16)

    def test_warm_hit_no_open_and_gap_falls_back(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp).resolve()
            directory = base / "Native"
            directory.mkdir()
            header = directory / "Types.h"
            header.write_bytes(b"stable")
            config = dict(version=1, worker="unused.exe", cache="cache", win64_header_journal=True,
                          win64_header_usn_roots=["Native"], objects=[dict(source="Local.cpp", include_dirs=["Native"])])
            index = base / "cache/header-usn-v1.json"
            index.parent.mkdir()
            checkpoint = index.with_name("header-journal-v1.json")

            def check():
                build = Build(base / "plan.json", config, None, print)
                build.configure_header_cache(config)
                build.inventory(directory)
                self.assertEqual(build.file_hash(header), digest(header))
                cache, journal = build.header_cache, build.header_journal
                if cache.current != cache.previous:
                    write_json(index, cache.current)
                if cache.current:
                    write_json(checkpoint, journal.checkpoint())
                return journal.hits, cache.hits, cache.fallbacks

            if check()[-1] or not checkpoint.is_file():
                self.skipTest("Local NTFS volume unavailable")
            with patch("BinaryUsn.BinaryUsnCache.digest", side_effect=AssertionError("opened unchanged header")):
                self.assertEqual(check(), (1, 0, 0))
            for kind in ("truncated", "changed", "invalid index", "unreadable", "rewound", "missing"):
                saved = json.loads(checkpoint.read_text())
                cursor = saved["volumes"][header.drive]
                if kind == "truncated":
                    cursor[3] = 0
                elif kind == "changed":
                    cursor[1] += 1
                elif kind == "invalid index":
                    saved["index"] = "different"
                elif kind == "rewound":
                    cursor[3] += 1 << 45
                write_json(checkpoint, saved)
                if kind == "missing":
                    checkpoint.unlink()
                if kind == "unreadable":
                    (base / "event").write_text("record")
                    with patch("HeaderJournal.read_page", side_effect=PermissionError("unreadable")):
                        self.assertEqual(check(), (0, 1, 0))
                else:
                    self.assertEqual(check(), (0, 1, 0), kind)
                self.assertEqual(check(), (1, 0, 0), kind)

            before = header.stat()
            header.write_bytes(b"edited")
            os.utime(header, ns=(before.st_atime_ns, before.st_mtime_ns))
            self.assertEqual(check(), (0, 0, 0))
            with patch("HeaderJournal.volume_delta", side_effect=OSError("volume unavailable")), \
                    patch("BinaryUsn.volume_journal", side_effect=OSError("per-file unavailable")):
                self.assertEqual(check(), (0, 0, 1))
