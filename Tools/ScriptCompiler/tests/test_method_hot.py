"""Regression tests for class-scope replay, optional on Win64 with a matched tool set."""
from contextlib import contextmanager
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from MethodIncremental.HotParent import Pattern
from MethodIncremental.Source import Fallback


class MatchTests(unittest.TestCase):
    def test_only_the_reported_builtin_operand_may_differ(self):
        method = SimpleNamespace(qualified="View::Enabled", line=12)
        body = b"{ return Add<4>(9) + 11; }"
        report = f"operand {body.index(b'11')} 2\n"
        pattern = Pattern.observe(method, body, report)
        self.assertTrue(pattern.matches(method, body.replace(b"11", b"23")))
        for new in (b"01", b"1u", b"1 ", b"1", b"123", b"-7", b"10L", b" 1"):
            self.assertFalse(pattern.matches(method, body.replace(b"11", new)))
        for old, new in ((b"4", b"5"), (b"9", b"0"), (b"+", b"-")):
            self.assertFalse(pattern.matches(method, body.replace(old, new)))
        self.assertIsNone(Pattern.observe(method, body, report * 2))
        self.assertIsNone(Pattern.observe(method, body, "operand 999 2\n"))
        self.assertIsNone(Pattern.observe(method, body, ""))
        method.line += 1
        self.assertFalse(pattern.matches(method, body))

    def test_selection_never_matches_generated_or_ambiguous_paths(self):
        from MethodIncremental.Service import select
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            tool = root / "UEClingMethodCompiler.exe"
            tool.touch()
            build = SimpleNamespace(worker=root / "driver.exe", path=Path, binary_paths=set(), script_root=root)
            for name in ("../Panel.cpp", "Panel.h", "UEClingGenerated/Panel.cpp",
                         "ScriptBlueprints/Panel.cpp", "Panel.gen.cpp", str(root / "Panel.cpp")):
                self.assertIsNone(select(build, [{"source": str(root / name)}], name))
            node = dict(source=str(root / "Panel.cpp"))
            for options in ({"pch": "Shared"}, {"arguments": ["-include", "other.h"]},
                            {"arguments": ["-fcxx-exceptions"]}, {"arguments": ["-fexceptions"]}):
                self.assertIsNone(select(build, [node | options], "Panel.cpp"))
            self.assertIsNone(select(build, [node, node.copy()], "Panel.cpp"))
            self.assertFalse(build.binary_paths)
            self.assertEqual(select(build, [node], "Panel.cpp"), tool)

    def test_rejects_incomplete_objects_and_invalid_receipts(self):
        from MethodIncremental.Link import externals, verify_image
        from MethodIncremental.Service import inspect
        from CompileDiscovery import RetryDiscovery
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "Panel.cpp"
            obj = root / "Panel.obj"
            obj.write_bytes(b"bad")
            with self.assertRaises(ValueError):
                externals(obj)
            with self.assertRaises(ValueError):
                verify_image(obj, set(), set())
            owner = SimpleNamespace(build=SimpleNamespace(method_source=source))
            record = obj.with_name("methods.json")
            for data in (b"{", b"null", b"{}", b'{"version":1,"source":42}'):
                record.write_bytes(data)
                with self.assertRaises(RetryDiscovery):
                    inspect(owner, source, obj, {"methods": str(record)})

    def test_private_object_copy_fallback_and_publication_mismatch(self):
        from MethodIncremental.Service import _materialize
        from CompileDiscovery import RetryDiscovery
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "base.obj"
            source.write_bytes(b"original")
            expected = hashlib.sha256(b"original").hexdigest()
            copied = source.with_name("copied.obj")
            with patch("MethodIncremental.Service.os.link", side_effect=OSError("no links")):
                _materialize(source, copied, expected)
            self.assertEqual(copied.read_bytes(), source.read_bytes())
            with self.assertRaises(RetryDiscovery):
                _materialize(source, source.with_name("stale.obj"), "0" * 64)
            with self.assertRaises(RetryDiscovery):
                _materialize(source, copied, expected)

    def test_one_pass_compares_two_snapshots_and_later_reopens_the_header(self):
        from FilePrefix import Guard
        header = Path("dependency.h")
        proof = Guard.__new__(Guard)
        proof.cursors = {}
        proof.mutable = {header: hashlib.sha256(b"111").digest()}
        observed = {}
        with patch("FilePrefix.read_stable", side_effect=[b"111", b"222"]) as read:
            proof.check(observations=observed)
            proof.check(observations=observed)
            self.assertEqual(read.call_count, 1)
            proof.mutable[header] = hashlib.sha256(b"222").digest()
            with self.assertRaises(ValueError):
                proof.check(observations=observed)
            proof.check(observations={})
            self.assertEqual(read.call_count, 2)


TOOLS = ("UECLING_TEST_WORKER", "UECLING_TEST_METHOD_COMPILER", "UECLING_TEST_CLONE_WORKER")


@unittest.skipUnless(os.name == "nt" and all(os.getenv(name) for name in TOOLS), "needs Win64 method tools")
class HotSessionTests(unittest.TestCase):
    def setUp(self):
        from MethodIncremental import Session
        worker, compiler, clone = (os.environ[k] for k in TOOLS)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.header = root / "Library.h"
        self.header.write_bytes(b"#pragma once\ntemplate<int N> int Add(int x) { return N+x; }\n")
        module = root / "module.modulemap"
        module.write_text('module UELib { header "Library.h" export * }\n')
        self.source = root / "Panel.cpp"
        self.base = (b'#include "Library.h"\nstruct Panel {\n'
                     b' int First() const { return 4; }\n'
                     b' int Second() const { return First()+1; }\n};\n'
                     b'extern "C" __declspec(dllexport) int Run() { return Panel{}.Second(); }\n')
        self.source.write_bytes(self.base)
        args = ["clang", "--no-default-config", "-nostdinc", "-std=c++20", "-fno-exceptions",
                "-O0", "-gcodeview", "-g", "-fmodules", "-fno-implicit-module-maps",
                "-I", root.as_posix(), "-fmodule-map-file=" + module.as_posix()]
        flags = root / "clang.rsp"
        pcm = root / "pcm"
        flags.write_text(subprocess.list2cmdline([*args, "-fmodules-cache-path=" + pcm.as_posix(),
                                                  "-fsyntax-only", self.source.as_posix()]), encoding="utf8")
        subprocess.run([worker, "--compile-only", flags], cwd=root, check=True, timeout=30,
                       creationflags=subprocess.CREATE_NO_WINDOW)
        self.pin, = pcm.rglob("*.pcm")
        self.flags = args
        flags.write_text(subprocess.list2cmdline([*args, "-fno-implicit-modules",
                                                  "-fmodule-file=UELib=" + self.pin.as_posix(), "-c"]), encoding="utf8")
        self.s = Session(compiler, flags, self.source, root / "out", use_journal=False, clone_worker=clone)
        self.addCleanup(self.s.close)
        self.assertIsNotNone(self.s.hot, self.s.jobs)

    def edit(self, value, n=7, defer=False):
        self.source.write_bytes(self.base.replace(b"return 4;", f"return Add<{n}>(2) + {value};".encode()))
        return self.s.update(defer_accept=defer)

    def test_one_accepted_shape_reuses_helpers_and_a_new_argument_does_not(self):
        first = self.edit(11, defer=True)
        self.assertEqual(len(first.samples), 1)
        self.edit(12)
        self.assertIsNone(self.s.future)  # First result was never acknowledged.
        self.s.accepted(first)
        self.assertIsNone(self.s.future)  # Stale acknowledgement.
        self.edit(13)
        self.assertIsNotNone(self.s.future)
        self.s.future.result(timeout=40)
        revision = self.edit(14)
        self.assertEqual(self.s.jobs[-1]["kind"], "replay")
        self.assertEqual(self.s.jobs[-1]["instantiations"], 0)
        self.assertGreater(self.s.jobs[-1]["hits"], 0)
        self.assertEqual(len(revision.link_objects), 2)
        self.assertEqual(self.edit(14).link_objects, revision.link_objects)
        self.assertEqual(len(self.edit(14, n=8).link_objects), 1)
        self.assertEqual(self.s.jobs[-1]["kind"], "primary")
        self.assertGreater(self.s.jobs[-1]["instantiations"], 0)
        self.edit(15)
        self.assertEqual(self.s.jobs[-1]["kind"], "replay")
        revision.link_objects[1].path.write_bytes(b"corrupt")
        with self.assertRaises(Fallback):
            self.s.verify(revision)
        recovered = self.edit(14)
        self.assertEqual(len(recovered.link_objects), 1)
        self.assertEqual(recovered.compiled, ("Panel::First",))
        self.assertEqual(self.s.jobs[-1]["kind"], "primary")
        self.assertFalse(self.s.promoted)

    def test_expired_parent_recreated_but_pcm_modification_rejected(self):
        pid = self.s.hot.process.pid
        self.s.hot.close()  # Equivalent to an expired worker, no wall-clock sleep.
        revision = self.edit(11)
        self.assertNotEqual(self.s.hot.process.pid, pid)
        revision.objects[0].path.write_bytes(b"bad")
        self.assertTrue(self.edit(11).compiled)
        self.s.binaries.close()
        self.s.hot.close()
        self.pin.write_bytes(b"stale generation")
        with self.assertRaises(Fallback):
            self.edit(12)

    def test_restart_checks_original_inputs_and_recovers_helper_ownership(self):
        from dataclasses import replace
        from MethodIncremental.Recovery import Request, save
        from MethodIncremental.Session import digest
        self.s.recipe = "test-restore"
        seed, checksum = save(self.s, SimpleNamespace(file_hash=digest))
        self.edit(11)
        self.edit(12)
        self.s.future.result(timeout=40)
        edit = self.edit(13)
        self.assertEqual(len(edit.link_objects), 2)
        slot = edit.objects[0].slot
        inputs = tuple((o.path, o.sha256) for o in edit.link_objects)
        request = Request(seed, checksum, self.s.base, self.s.tool, self.s.clone_worker, self.source,
                          digest(self.source), self.s.cwd, (), self.s.environment, (slot,), {slot: 1}, inputs)
        self.s.close()
        with request.warm() as recovered:
            self.assertEqual(recovered.update().link_objects, edit.link_objects)
            self.source.write_bytes(self.source.read_bytes().replace(b"First()+1", b"First()+2"))
            change = recovered.update()
            self.assertEqual(change.cached, ("Panel::First",))
            self.assertEqual(change.compiled, ("Panel::Second",))
            self.assertEqual(change.link_objects[-1], edit.link_objects[-1])
        with self.assertRaisesRegex(ValueError, "overtook"):
            request.warm()
        self.source.write_bytes(edit.source)
        with self.assertRaisesRegex(ValueError, "resume file changed"):
            replace(request, checksum="0"*64).warm()
        # Even a replacement between verification of the receipt and
        # pinning the baseline after the background parse is rejected.
        def object_replaced(path):
            return "0"*64 if path == request.obj else digest(path)
        with patch("MethodIncremental.Session.digest", side_effect=object_replaced):
            with self.assertRaisesRegex(ValueError, "baseline object changed during restart"):
                request.warm()
        # A timestamp-preserving edit to the PCM's source must never
        # re-authorize a cached resolver by simply opening a fresh guard.
        saved = self.header.stat()
        self.header.write_bytes(self.header.read_bytes().replace(b"N+x", b"N-x"))
        os.utime(self.header, ns=(saved.st_atime_ns, saved.st_mtime_ns))
        with self.assertRaises(ValueError):
            request.warm()

    def test_managed_service_links_deltas_and_reopens_the_action_without_a_parent(self):
        from BinaryReadSession import BinaryReadSession
        from BuildIncremental import Build, initialize_caches, locked_cache, save_caches
        from CompileDiscovery import RetryDiscovery
        from FileClone import FileClonePool
        from MethodIncremental.Link import verify_image
        import PcmCompanions
        from ScriptReload import Reload

        worker, compiler, clone = (Path(os.environ[k]) for k in TOOLS)
        if compiler.parent != worker.parent:
            self.skipTest("requires a paired method compiler beside the file compiler")
        self.s.close()
        root = self.source.parent
        scripts = root / "Scripts"
        scripts.mkdir()
        header = scripts / "Prefix.h"
        header.write_bytes(b"// Shared prefix\n")
        source = scripts / "Panel.cpp"
        module = root / "module.modulemap"
        node = dict(id="Panel", source=str(source), arguments=["-fno-exceptions"], header_module_map=str(module))
        link = dict(id="Main", objects=["Panel"], arguments=["/NOENTRY", "/threads:1"])
        plan = dict(version=1, directory=str(root), worker=str(worker), cache=str(root / "cache"),
                    win64_usn_cache=True)
        case = self

        class FixedMap(Build):
            @contextmanager
            def consumer_modules(self, path, key, arguments):
                case.assertEqual(path, module)
                arguments[:] = case.flags
                yield self.snapshot([module, case.pin])

        def publish(pool, text, *, stale=False):
            source.write_bytes(text)
            log = []
            b = FixedMap(root / "profile.json", plan, None, log.append)
            b.clone_objects, b.clone_worker, b.clone_header = {"Panel"}, clone, header
            b.versioned_images = b.typed_clones = True
            b.environment.update(UECLING_PCM_TYPES="1", UECLING_PCM_METHODS="1")
            b.pcm_companions = PcmCompanions.Cache(b)
            b.file_parent = pool
            b.script_reload = reload = Reload(b, pool)
            reload.configure([node])
            self.assertEqual(reload.method_tool, compiler)
            result = {}
            with locked_cache(b.cache):
                b.binary_session = binaries
                initialize_caches(b, plan)
                b.binary_paths.update([clone, case.pin])
                obj = b.compile(node, None, "obj")
                self.assertIn("methods", b.actions["obj-Panel"]["outputs"], log)
                objects = {"Panel": obj}
                reload.inspect([node], objects)
                outputs = b.link(link, objects)
                if stale:
                    source.write_bytes(self.base)
                reload.finish(link, objects, result)
                save_caches(b)
                from MethodIncremental.Service import published
                published(reload)
            self.assertTrue(outputs["dll"].is_file())
            return result["function_reload"], outputs

        edit = self.base.replace(b"return 4;", b"return Add<7>(2) + 11;")
        with patch.dict(os.environ, UECLING_METHOD_SOURCE="Panel.cpp", UECLING_FUNCTION_RELOAD="0"), \
                BinaryReadSession() as binaries:
            with FileClonePool(1) as first:
                original, base_images = publish(first, self.base)
                self.assertNotIn("changes", base_images)
                self.assertEqual(original["version"], 1)
                changed, images = publish(first, edit)
                self.assertIn(str(header), first.method_session.verified_headers)
                self.assertEqual(original["anchor"], changed["anchor"])
                self.assertEqual(changed["version"], 2)
                self.assertEqual(images["dll"], base_images["dll"])
                self.assertEqual(images["pdb"], base_images["pdb"])
                self.assertEqual(images["changes"].parent, images["dll"].parent)
                self.assertNotEqual(images["changes"], images["dll"])
                self.assertEqual([u["edits"] for u in changed["units"]], [[0], []])
                verify_image(images["changes"], set(), {changed["units"][0]["id"]})
                with self.assertRaises(ValueError):
                    verify_image(images["changes"], set(), {"bad-id"})
            with FileClonePool(1) as second:
                self.assertEqual(publish(second, edit), (changed, images))
                self.assertIsNone(second.method_session)
                self.assertIsNotNone(second.method_restart)
                ready = second.method_restart.future.result(timeout=60)
                self.assertTrue(ready.hot)
                self.assertFalse(any(j["job"] == "base" for j in ready.jobs))
                self.assertEqual(len(ready.cache), 1)
                # A fresh parser inherits no addresses. The original code
                # and slot contract are still the ones in the live DLL.
                rebased, images = publish(second, edit.replace(b"11", b"12"))
                self.assertIs(second.method_session, ready)
                self.assertEqual(original["anchor"], rebased["anchor"])
                self.assertEqual(images["dll"], base_images["dll"])
                self.assertIn("changes", images)
                with self.assertRaises(RetryDiscovery):
                    publish(second, edit.replace(b"11", b"13"), stale=True)
                saved = header.stat()
                header.write_bytes(b"// Shared prefiX\n")
                os.utime(header, ns=(saved.st_atime_ns, saved.st_mtime_ns))
                old_session = second.method_session
                replacement, images = publish(second, edit.replace(b"11", b"14"))
                self.assertIsNot(old_session, second.method_session)
                self.assertEqual(replacement["version"], 1)
                self.assertNotIn("changes", images)


if __name__ == "__main__":
    unittest.main()
