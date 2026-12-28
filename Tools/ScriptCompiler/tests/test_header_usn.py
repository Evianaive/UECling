"""Native header digest reuse, including offline changes on Win64 NTFS."""
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import BinaryUsn
from BuildIncremental import Build, build_plan, digest, write_json


class HeaderUsnTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.native = self.root / "Native"
        self.source = self.root / "Scripts"
        self.native.mkdir()
        self.source.mkdir()
        self.plan = self.root / "plan.json"
        self.index = self.root / "cache/header-usn-v1.json"

    def test_only_explicit_include_roots_without_sources_or_cache(self):
        for roots in ("Native", ["Other"], ["Scripts"], ["."]):
            with self.subTest(roots=roots):
                plan = dict(version=1, directory=".", cache="cache", worker="worker.exe",
                            win64_header_usn_roots=roots,
                            objects=[dict(source="Scripts/A.cpp", include_dirs=["Scripts", "Native", "."])])
                with self.assertRaises(ValueError):
                    Build(self.plan, plan, None, print).configure_header_cache(plan)

    def test_batch_volume_lookup_and_recheck_between_builds(self):
        headers = [self.native / name for name in ["Core.h", "vector", "Types.inl"]]
        for h in headers:
            h.write_text("initial")
        self.index.parent.mkdir()
        with patch("BinaryUsn.volume_journal", wraps=BinaryUsn.volume_journal) as query:
            for iteration in range(2):
                cache = BinaryUsn.BinaryUsnCache(self.index, batch_volumes=True)
                for h in headers:
                    self.assertEqual(cache.digest(h, digest), digest(h))
                if cache.fallbacks:
                    self.skipTest("No usable local NTFS journal")
                self.assertEqual(cache.hits, iteration * len(headers))
                self.assertEqual(query.call_count, iteration + 1)
                write_json(self.index, cache.current)
        with patch("BinaryUsn.volume_journal", side_effect=PermissionError("No journal access")):
            cache = BinaryUsn.BinaryUsnCache(self.index, batch_volumes=True)
            for h in headers:
                self.assertEqual(cache.digest(h, digest), digest(h))
            self.assertEqual((cache.hits, cache.fallbacks, cache.current), (0, len(headers), {}))

    def test_disabled_journal_probed_once_per_batch_but_every_file_rehashed(self):
        header = self.native / "Engine.h"
        header.write_bytes(b"old")
        stamp = header.stat()
        with patch("BinaryUsn.volume_journal", side_effect=OSError("journal off")) as query:
            for iteration in range(2):
                cache = BinaryUsn.BinaryUsnCache(self.index, batch_volumes=True)
                for content in (b"old", b"new"):
                    header.write_bytes(content)
                    os.utime(header, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
                    self.assertEqual(cache.digest(header, digest), digest(header))
                self.assertEqual(cache.current, {})
                self.assertEqual(cache.fallbacks, 2)
                self.assertEqual(query.call_count, iteration + 1)

    def test_journal_discontinuity_or_later_write_never_hits(self):
        header = self.native / "Core.h"
        header.write_bytes(b"header")
        self.index.parent.mkdir()
        cache = BinaryUsn.BinaryUsnCache(self.index, batch_volumes=True)
        cache.digest(header, digest)
        if cache.fallbacks:
            self.skipTest("No usable local NTFS journal")
        write_json(self.index, cache.current)
        volume, journal, _, usn, *_ = cache.current[str(header)][0]
        for state, expected in [((volume, journal+1, usn+1, 0), 0),
                                ((volume, journal, usn, 0), 1),
                                ((volume, journal, usn+2, usn+1), 1)]:
            with self.subTest(state=state), patch("BinaryUsn.volume_journal", return_value=state):
                cache = BinaryUsn.BinaryUsnCache(self.index, batch_volumes=True)
                self.assertEqual(cache.digest(header, digest), digest(header))
                self.assertEqual((cache.hits, cache.fallbacks), (0, expected))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER")
    def test_offline_header_edits_and_include_shadowing(self):
        self.check_offline_changes(False)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER")
    def test_journal_offline_header_edits_and_include_shadowing(self):
        self.check_offline_changes(True)

    def check_offline_changes(self, use_journal):
        shadow = self.root / "First"
        shadow.mkdir()
        mapping = self.native / "module.modulemap"
        mapping.write_text('module Base { header "Base.h" export * }\n')
        (self.native / "Base.h").write_text('#pragma once\n#include "Leaf.h"\n')
        leaf = self.native / "Leaf.h"
        leaf.write_text("#pragma once\nconstexpr int N = 1;\n")
        text = self.native / "Flags.h"
        text.write_text("#pragma once\nconstexpr int F = 1;\n")
        script = self.source / "Script.h"
        script.write_text("constexpr int S = 1;\n")
        cpp = self.source / "Main.cpp"
        cpp.write_text('#include "Base.h"\n#include "Flags.h"\n#include "Script.h"\nint f(){return N+S+F;}\n')
        includes = [str(shadow), str(self.native)]
        configuration = dict(version=1, directory=str(self.source), cache=str(self.index.parent),
                             worker=os.environ["UECLING_TEST_WORKER"], win64_header_usn_roots=includes,
                             win64_header_journal=use_journal,
                             objects=[dict(id="Main", source=cpp.name, arguments=["-std=c++20"],
                                           include_dirs=includes, header_module_map=str(mapping))])
        write_json(self.plan, configuration)

        def build():
            paths = build_plan(self.plan, None, None, lambda _: None)
            return paths["objects"]["Main"], set(self.index.parent.rglob("*.pcm"))

        def change(path, value, replace=False):
            info = path.stat()
            dest = path.with_suffix(".tmp") if replace else path
            dest.write_bytes(path.read_bytes().replace(b"= 1", value))
            os.utime(dest, ns=(info.st_atime_ns, info.st_mtime_ns))
            if replace:
                dest.replace(path)
            self.assertEqual(info.st_mtime_ns, path.stat().st_mtime_ns)
            self.assertEqual(info.st_size, path.stat().st_size)

        initial, pcms = build()
        self.assertEqual((initial, pcms), build())
        if self.index.exists():
            cached = json.loads(self.index.read_text())
            self.assertNotIn(str(script), cached)
            self.assertNotIn(str(cpp), cached)
        change(script, b"= 2")
        edited, same = build()
        self.assertNotEqual(initial, edited)
        self.assertEqual(same, pcms)
        change(leaf, b"= 3")
        native_edit, new = build()
        self.assertNotEqual(edited, native_edit)
        self.assertEqual(len(new - pcms), 1)
        change(text, b"= 4", replace=True)
        replaced, same = build()
        self.assertNotEqual(replaced, native_edit)
        self.assertEqual(new, same)
        earlier = shadow / "Flags.h"
        earlier.write_text("constexpr int F = 5;\n")
        moved, _ = build()
        self.assertNotEqual(moved, replaced)
        cpp.write_text(cpp.read_text() + "static_assert(N == 3 && F == 5 && S == 2);\n")
        build()
        earlier.unlink()
        cpp.write_text(cpp.read_text().replace("F == 5", "F == 4"))
        build()
        if use_journal:
            # A sync replaces the entire tree with the same names, lengths
            # and mtimes. Do not depend on a per-leaf rename record.
            import shutil
            other = self.root / "Synced"
            shutil.copytree(self.native, other)
            changed = other / "Leaf.h"
            before = leaf.stat()
            changed.write_bytes(changed.read_bytes().replace(b"= 3", b"= 7"))
            os.utime(changed, ns=(before.st_atime_ns, before.st_mtime_ns))
            self.native.rename(self.root / "Backup")
            other.rename(self.native)
            self.assertEqual(leaf.stat().st_mtime_ns, before.st_mtime_ns)
            cpp.write_text(cpp.read_text().replace("N == 3", "N == 7"))
            build()
            cpp.write_text(cpp.read_text().replace("N == 7", "N == 3"))
            leaf.write_text(leaf.read_text().replace("= 7", "= 3"))
            build()
        leaf.write_text(leaf.read_text().replace("= 3", "= 6"))
        with patch("BinaryUsn.volume_journal", side_effect=PermissionError("No journal access")):
            with self.assertRaisesRegex(ValueError, "Worker exited"):
                build()
            cpp.write_text(cpp.read_text().replace("N == 3", "N == 6"))
            build()
