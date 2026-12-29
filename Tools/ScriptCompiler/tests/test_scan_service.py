"""Safety boundary for persistent Win64 -M workers, independent of the editor."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch
import os
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import Build, dependency_names, write_response
from NativeSearch import NativeSearch
from ScanService import ScanPool, ScanWorker, native_snapshot


class ScanServiceTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.native = self.root / "Native"
        self.cache = self.root / "Cache"
        self.scripts = self.root / "Scripts"
        for directory in (self.native, self.scripts, self.cache):
            directory.mkdir()
        self.search = NativeSearch()
        self.search.begin()
        self.key = (self.native, self.cache)
        self.build = SimpleNamespace(native_search=self.search, header_prefixes=(str(self.native) + os.sep,),
                                     inventories={self.native: "digest"}, cache=self.cache)

    def test_native_probes_stay_on_bootstrap_roots_only_in_current_job(self):
        self.search.records[self.key] = ({}, ("digest", set()))
        self.build.scan_executable = self.native / "Worker.exe"
        self.build.directory, self.build.global_inputs = self.scripts, []
        self.build.file_hash = self.build.snapshot = lambda value: "test"
        response = self.cache / "entries.rsp"
        with ScanPool() as sessions, ThreadPoolExecutor(max_workers=1) as pool:
            sessions.run = lambda identity, snapshot, *args: snapshot
            sessions.advance(self.build)
            before = native_snapshot(self.build)
            extra = self.native / "Extra"
            self.build.header_prefixes += (str(extra) + os.sep,)
            self.build.inventories[extra] = "extra"
            self.search.records[extra, self.cache] = ({}, ("extra", set()))
            self.assertNotEqual(native_snapshot(self.build), before)
            self.assertEqual(sessions.submit(pool, self.build, response, None).result(), before)
            self.search.begin()
            self.search.records.update(self.search.old)
            self.assertEqual(sessions.submit(pool, self.build, response, None).result(), native_snapshot(self.build))

    def test_only_covered_namespaces_can_reuse_entries(self):
        self.assertIsNone(native_snapshot(self.build))
        self.search.records[self.key] = ({}, ("digest", set()))
        self.assertTrue(native_snapshot(self.build)[2])
        self.search.begin()
        self.search.records[self.key] = self.search.old[self.key]
        # Same directory object is insufficient when the journal has a gap.
        self.assertTrue(native_snapshot(self.build)[2])
        self.search.deltas[self.native.drive] = ({(1 << 62) + 5}, set())
        epoch, roots, reset, changed = native_snapshot(self.build)
        self.assertEqual((epoch, roots), (2, (self.native.as_posix() + "/",)))
        self.assertFalse(reset)
        self.assertEqual(changed, [str((1 << 62) + 5)])
        self.search.records[self.key] = ({}, ("digest", set()))
        self.assertTrue(native_snapshot(self.build)[2], "A fresh inventory can have the same spellings")
        self.build.inventories.clear()
        self.assertIsNone(native_snapshot(self.build))

    def test_idle_epochs_must_be_continuous_with_bounded_deltas(self):
        slot = ScanWorker()
        slot.epoch, slot.roots = 4, ("D:/Native/",)
        slot.advance((5, slot.roots, False, ["1", "2"]))
        slot.advance((6, slot.roots, False, ["1", "3"]))
        self.assertEqual(slot.epoch, 6)
        self.assertEqual(slot.pending_changes, {"1", "2", "3"})
        slot.advance((7, slot.roots, True, []))
        slot.advance((7, ("D:/Other/",), False, []))
        slot.advance((8, slot.roots, False, []))
        self.assertEqual(slot.epoch, 6)
        with patch("ScanService.MAX_CHANGED_FILES", 3):
            slot.advance((7, slot.roots, False, ["4"]))
        self.assertIsNone(slot.epoch)
        self.assertFalse(slot.pending_changes)

    def test_an_incomplete_reply_falls_back_without_reusing_partial_output(self):
        response = self.cache / "Check.rsp"
        dep, log = response.with_suffix(".d"), response.with_suffix(".log")
        dep.write_text("partial")
        log.write_text("partial")

        def fallback(build, mode, rsp, trace):
            self.assertFalse(dep.exists())
            self.assertEqual(mode, "--compile-only")
            self.assertEqual((rsp, trace), (response, log))
            trace.write_text("original")
            dep.write_text("complete")

        with ScanPool() as pool, patch("ScanService.ScanWorker.scan", side_effect=BrokenPipeError()), \
                patch.object(Build, "run_worker", new=fallback):
            self.assertIn("fallback", pool.run(None, None, self.build, response, log))
        self.assertEqual((log.read_text(), dep.read_text()), ("original", "complete"))

    def test_verify_mode_keeps_the_full_scan_on_disagreement(self):
        response = self.cache / "Probe.rsp"
        dep, log = response.with_suffix(".d"), response.with_suffix(".log")
        self.build.environment = {"UECLING_DEPENDENCY_SCAN": "verify"}

        def wrong(*_):
            log.write_text("candidate")
            dep.write_text("same")
            return "pid=1"

        def original(*_):
            log.write_text("original")
            dep.write_text("same")

        with ScanPool() as pool, patch("ScanService.ScanWorker.scan", new=wrong), \
                patch.object(Build, "run_worker", new=original):
            note = pool.run(("companion",), None, self.build, response, log)
        self.assertIn("mismatch", note)
        self.assertEqual(log.read_text(), "original")

    def test_guard_key_never_projects_the_body_or_accepts_untracked_directives(self):
        from ResolveUeModules import guarded_source_key
        code = b'#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS\n#include "Panel.h"\nint x = 1;\n#endif\n'
        key = guarded_source_key(code)
        self.assertTrue(key.startswith("source:closed-guards:"))
        for changed in (b"2", b"3"):
            self.assertNotEqual(key, guarded_source_key(code.replace(b"1", changed)))
        for line in (b"#include HEADER", b"#include \"../Other.h\"", b"#include </local.h>",
                     b"#pragma once", b"#embed \"data.bin\"", b"import X;", b"__has_include(X)",
                     b"__TIMESTAMP__", b"??=include HEADER", b"#define X a ## b", b"%:include HEADER",
                     b"#inc\\\nlude HEADER"):
            self.assertIsNone(guarded_source_key(code + line + b"\n"), line)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER") and os.getenv("UECLING_TEST_CLONE_WORKER"),
                         "Set the Win64 Worker pair for the integration test")
    def test_guarded_cpp_requires_closed_scan_and_full_input(self):
        from BuildIncremental import locked_cache
        from ResolveUeModules import scan_entries

        plan = dict(version=1, directory="Scripts", cache="../Cache", worker=os.environ["UECLING_TEST_WORKER"])
        main = self.scripts / "Panel.cpp"
        header = self.scripts / "Tools.h"
        main.write_text('#if WITH_EDITOR\n#include "Tools.h"\nint x = 1;\n#endif\n')
        header.write_text('#pragma once\n')
        with ScanPool() as sessions, ThreadPoolExecutor(max_workers=1) as pool:
            def scan(editor=1, proof_ok=True):
                messages = []
                build = Build(self.root / "plan.json", plan, None, messages.append)
                self.search.begin()
                build.native_search = self.search
                build.scan_pool = sessions
                build.scan_executable = Path(os.environ["UECLING_TEST_CLONE_WORKER"])
                build.submit_dependency_scan = lambda jobs, rsp, log, proof, one_shot: sessions.submit(
                    jobs, build, rsp, log, proof if proof_ok else None)
                node = dict(id="Panel", source="Panel.cpp", arguments=["-std=c++20", f"-DWITH_EDITOR={editor}"])
                with locked_cache(build.cache):
                    result = scan_entries(build, node, build.cache, True, write_response, dependency_names, pool)
                    result = result() if callable(result) else result
                    files = {Path(s).name for s in dependency_names(result["dependencies"])}
                    self.assertEqual("Tools.h" in files, bool(editor))
                return "reused include-scan-Panel" in messages

            self.assertFalse(scan(proof_ok=False))
            self.assertFalse(scan())
            self.assertTrue(scan())
            main.write_text(main.read_text().replace("1;", "2;"))
            self.assertFalse(scan())
            self.assertTrue(scan())
            header.write_text("#pragma once\nint new_declaration;\n")
            self.assertFalse(scan())
            self.assertTrue(scan())
            self.assertFalse(scan(editor=0))
            self.assertTrue(scan(editor=0))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER") and os.getenv("UECLING_TEST_CLONE_WORKER"),
                         "Set the Win64 Worker pair for the integration test")
    def test_body_changes_require_proof_and_respect_forbidden_names(self):
        from BuildIncremental import locked_cache
        from ResolveUeModules import scan_entries

        plan = dict(version=1, directory="Scripts", cache="../Cache", worker=os.environ["UECLING_TEST_WORKER"])
        node = dict(id="Main", source="Main.cpp", arguments=["-std=c++20"])
        main = self.scripts / "Main.cpp"
        (self.scripts / "Rules.h").write_text(
            "#define TWO(a,b) a+b\n#define Old replaced\n#undef Old\n#pragma GCC poison Old\n"
            "#define X temporary\n#undef X\n")
        with ScanPool() as sessions, ThreadPoolExecutor(max_workers=1) as pool:
            def scan(body, managed=True):
                main.write_text('#include "Rules.h"\n' + body + "\n")
                messages = []
                build = Build(self.root / "plan.json", plan, None, messages.append)
                if managed:
                    self.search.begin()
                    build.native_search = self.search
                    build.scan_pool = sessions
                    build.scan_executable = Path(os.environ["UECLING_TEST_CLONE_WORKER"])
                    build.submit_dependency_scan = lambda jobs, rsp, log, proof, one_shot: sessions.submit(
                        jobs, build, rsp, log, proof)
                with locked_cache(build.cache):
                    result = scan_entries(build, node, build.cache, True, write_response, dependency_names,
                                          pool if managed else None)
                    if callable(result):
                        result = result()
                    self.assertEqual({Path(s).name for s in dependency_names(result["dependencies"])},
                                     {"Main.cpp", "Rules.h"})
                return "reused include-scan-Main" in messages

            self.assertFalse(scan("int first;"))
            self.assertTrue(scan("int next;"))
            self.assertTrue(scan("int first;\nint other;"))
            for body in ("int Old;", "int first;\nint Old;", "int y=TWO(1);"):
                with self.assertRaises(ValueError):
                    scan(body)
            self.assertTrue(scan("int first;"))
            # X is a historical macro only. TWO is still defined even
            # though a member access without () doesn't expand it.
            self.assertFalse(scan("    return Round(Value.X * 0.5);"))
            self.assertTrue(scan("    return 1 + Round(Value.X * 0.5);"))
            self.assertTrue(scan("    return Round(Value.X * 0.5);"))
            self.assertFalse(scan("    return Value.TWO;"))
            self.assertFalse(scan("    return 1 + Value.TWO;"))
            self.assertFalse(scan("int first;", managed=False))
            self.assertTrue(scan("int first;", managed=False))
            self.assertFalse(scan("int next;", managed=False))
            with self.assertRaises(ValueError):
                scan("int y=TWO(1);", managed=False)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER") and os.getenv("UECLING_TEST_CLONE_WORKER"),
                         "Set the Win64 Worker pair for the integration test")
    def test_repeated_writes_under_one_open_handle(self):
        # Verify both the C++ cache and the Python journal gate, including
        # coalesced NTFS writes. A system without a readable journal must
        # still return the correct results without retaining file buffers.
        compiler = Path(os.environ["UECLING_TEST_WORKER"])
        companion = Path(os.environ["UECLING_TEST_CLONE_WORKER"])
        plan = dict(version=1, directory="Scripts", cache="../Cache", worker=str(compiler))
        main = self.scripts / "Main.cpp"
        main.write_text('#include "Select.h"\n')
        selector = self.native / "Select.h"
        for h in ("A.h", "B.h"):
            (self.native / h).write_text("#pragma once\n")
        selector.write_bytes(b'#include "A.h"\n')
        stamp = selector.stat()
        digests = {}
        notes = []
        with ScanPool() as sessions, ThreadPoolExecutor(max_workers=1) as pool:
            def check(leaf=None, *, without_journal=False):
                self.search.begin()
                build = Build(self.root / "plan.json", plan, None, self.fail)
                build.hashes.update(digests)
                build.native_search = self.search
                build.header_prefixes = (str(self.native) + os.sep,)
                build.scan_executable = companion
                build.environment["UECLING_DEPENDENCY_SCAN"] = "verify"
                if without_journal:
                    with patch("NativeSearch.volume_delta", side_effect=OSError("no journal")):
                        build.inventory(self.native)
                    self.assertIsNone(native_snapshot(build))
                else:
                    build.inventory(self.native)
                if leaf is None:
                    sessions.advance(build)
                    return
                response = self.cache / f"Probe{len(notes)}.rsp"
                dep = response.with_suffix(".d")
                write_response(response, ["clang", "--no-default-config", "-nostdinc", "-I", self.native.as_posix(),
                                          "-H", "-fshow-skipped-includes", "-x", "c++", "-M", "-MG", "-MV",
                                          "-MT", "UEClingDependencies", "-MF", dep.as_posix(), main.as_posix()])
                proof = {} if without_journal else None
                notes.append(sessions.submit(pool, build, response, response.with_suffix(".log"), proof).result() or "")
                if without_journal and "verified" in notes[-1]:
                    self.assertIn("roots=0 status_hits=0 file_hits=0 bytes=0", notes[-1])
                    self.assertTrue(proof.get("closed"))
                digests.update(build.hashes)
                self.assertNotIn("mismatch", notes[-1])
                self.assertEqual({Path(x).name for x in dependency_names(dep)}, {"Main.cpp", "Select.h", leaf})

            check("A.h")
            check()
            check()
            check("A.h")
            selector.write_bytes(b'#include "B.h"\n')
            os.utime(selector, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
            check()
            check()
            check("B.h")
            selector.write_bytes(b'#include "A.h"\n')
            check("A.h")
            with selector.open("r+b", buffering=0) as handle:
                for name in ("B.h", "A.h", "B.h"):
                    handle.seek(0)
                    handle.write(f'#include "{name}"\n'.encode())
                    os.fsync(handle.fileno())
                    os.utime(selector, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
                    check(name)
            check("B.h")
            check("B.h", without_journal=True)
            selector.write_bytes(b'#include "A.h"\n')
            os.utime(selector, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
            check("A.h", without_journal=True)
            check("A.h")
            if any("verified" in v for v in notes):
                self.assertTrue(all("verified" in v for v in notes if v), notes)
            elif any(notes):
                self.assertTrue(all("unsupported scanner" in v for v in notes if v), notes)
