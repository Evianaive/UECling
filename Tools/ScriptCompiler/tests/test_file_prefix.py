"""Safety properties of the optional typed main-file prefix path."""
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from FileClone import FileClone, FileClonePool, dispatch_file
from FilePrefix import (Changed, Guard, PrefixService, REQUEST, Ticket, boundary,
                        implicit_roots, observed_paths)


class BoundaryTests(unittest.TestCase):
    @unittest.skipUnless(os.name == 'nt', "Windows drive probes")
    def test_bare_drive_requires_both_root_probe_and_unambiguous_worker_environment(self):
        directory = Path('F:/Project')
        roots = implicit_roots(('D:', 'F:', 'C:'), directory, {'=c:': 'C:/Users'})
        self.assertEqual(roots, {'D:'})
        self.assertFalse(implicit_roots(('D:',), directory, None))
        names = ['.', 'f:', 'D:', 'd:/', 'F:/Project/Panel.h']
        self.assertEqual(list(observed_paths(names, directory, roots)),
                         [directory, directory, Path('D:/'), Path('D:/'), directory/'Panel.h'])
        for bad in (['D:'], ['C:', 'C:/'], ['D:foo.h', 'D:/'], ['D:/a/../b'], ['F:foo.h']):
            with self.subTest(names=bad), self.assertRaisesRegex(ValueError, 'ambiguous input'):
                list(observed_paths(bad, directory, roots))

    def test_editor_guard_preserves_exact_source(self):
        opening = b'\xef\xbb\xbf#include "Tool.h"\r\n# if WITH_EDITOR // panel\r\n#include <Slate.h>\r\n\r\n'
        data = opening + b'class SPanel {};\r\n#endif\r\n'
        for flags in (["-DWITH_EDITOR=1"], ["-D", "WITH_EDITOR=1"], ["/DWITH_EDITOR=1"],
                      ["-DWITH_EDITORONLY_DATA=1", "-DWITH_EDITOR=1", "-DTEST=0"]):
            with self.subTest(flags=flags):
                self.assertEqual(boundary(data, flags), opening + b'class ')
        for flags in ([], ["-DWITH_EDITOR=0"], ["-DWITH_EDITORONLY_DATA=1"], ["-DWITH_EDITOR"],
                      ["-DWITH_EDITOR=1", "-UWITH_EDITOR"], ["-U", "WITH_EDITOR", "-DWITH_EDITOR=1"],
                      ["-DWITH_EDITOR=1", "/D", "WITH_EDITOR=0"]):
            with self.subTest(flags=flags):
                self.assertIsNone(boundary(data, flags))

    def test_editor_guard_keeps_other_directives_conservative(self):
        flags = ["-DWITH_EDITOR=1"]
        for guard in (b'#if !WITH_EDITOR', b'#if WITH_EDITOR && OTHER', b'#ifdef WITH_EDITOR',
                      b'#if WITH_EDITORONLY_DATA', b'#if WITH_EDITOR\n#if WITH_EDITOR',
                      b'#if WITH_EDITOR\n#else', b'#if WITH_EDITOR\n#elif OTHER',
                      b'#if WITH_EDITOR\n#endif', b'#undef WITH_EDITOR\n#if WITH_EDITOR',
                      b'#if WITH_EDITOR\n#line 5', b'#if WITH_EDITOR\n#include HEADER',
                      b'#if WITH_EDITOR\\', b'#if WITH_EDITOR\0'):
            with self.subTest(guard=guard):
                self.assertIsNone(boundary(guard + b'\n#include "Tool.h"\nint Test();\n', flags))
        self.assertIsNone(boundary(b'#include "Tool.h"\n#if WITH_EDITOR\nint F();\n#endif', flags))

    def test_exact_bytes_and_first_identifier(self):
        for opening in [b'#include <Core.h>\n', b'\xef\xbb\xbf// class\r\n  # include "One.h" // UE\r\n\r\n']:
            with self.subTest(opening=opening):
                self.assertEqual(boundary(opening + b'  int32 Score::Add(){}'), opening + b'  int32 ')

    def test_unsupported_prefix(self):
        for opening in [b'', b'#define MODE 3\n#include <Core.h>\n', b'#include HEADER\n',
                        b'#include <Core.h>\\\n', b'#include <Core.h>\n#if USE\n',
                        b'//x\\\n#include <Core.h>\n', b'#include <Core.h>\n\x00']:
            self.assertIsNone(boundary(opening + b'int F();'))
        self.assertIsNone(boundary(b'#include "T.h"\nSCOPE(Foo)'))

    def test_opt_in(self):
        with patch.dict(os.environ, {"UECLING_FILE_PREFIX": "off"}), FileClonePool(1) as pool:
            self.assertIsNone(pool.prefix)


class RoutingTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.folder = Path(temp.name)
        self.source = self.folder / 'Score.cpp'
        self.data = b'#include "Score.h"\nint32 Score() { return 7; }\n'
        self.source.write_bytes(self.data)
        self.prefix = PrefixService()
        self.addCleanup(self.prefix.close)
        self.parent = self.prefix.client = Mock(session=self.folder)
        self.parent.process.poll.return_value = None
        self.slot = Mock(key=('environment',), ticket=None)
        self.prefix.guard = Mock()
        self.recipe = self.prefix.active = SimpleNamespace(
            source=self.source, key=self.slot.key, trace=True, fixed=boundary(self.data),
            request=b'', capacity=len(self.data) + 1024)
        self.build = SimpleNamespace(file_prefix=self.prefix, report=Mock(),
            environment={'UECLING_TRACE_INCLUDES': '1'},
            hashes={str(self.source): hashlib.sha256(self.data).hexdigest()})
        read = patch('FilePrefix.read_stable', side_effect=Path.read_bytes)
        read.start()
        self.addCleanup(read.stop)

    def dispatch(self):
        dispatch_file(self.slot, self.build, self.source, self.folder)

    def test_scheduler_uses_guarded_opening_even_with_deep_cuts(self):
        data = b'#include "Tool.h"\n#if WITH_EDITOR\n#include "Slate.h"\nclass Panel {};\nint F();\n#endif'
        self.source.write_bytes(data)
        self.build.hashes[str(self.source)] = hashlib.sha256(data).hexdigest()
        self.build.script_reload = SimpleNamespace(cuts={self.source: [data.index(b'int F')]})
        self.build.cache = self.build.directory = self.folder
        self.build.snapshot = lambda files: {str(path): "unchanged" for path in files}
        self.build.global_inputs = []
        self.prefix.retire()
        for deep in ("0", "1"):
            with self.subTest(deep=deep), patch.dict(os.environ, UECLING_DEEP_PREFIX=deep), \
                    patch.object(self.prefix, 'prepare') as prepare:
                self.prefix.candidates[self.source] = (Path("clone"), Path("preamble"), ("-DWITH_EDITOR=1",), (), ())
                self.prefix.schedule(self.build)
                prepare.assert_called_once()
                self.assertEqual(prepare.call_args.args[1].fixed, data[:data.index(b'Panel')])

    def fallback(self):
        self.dispatch()
        self.slot.dispatch.assert_called_once()
        self.parent.dispatch.assert_not_called()
        self.assertIsNone(self.slot.ticket)

    def test_one_parent_and_exact_source(self):
        self.dispatch()
        self.parent.dispatch.assert_called_once()
        self.slot.dispatch.assert_not_called()
        self.assertEqual((self.folder / 'edit.sha256').read_text('ascii'), hashlib.sha256(self.data).hexdigest())
        self.assertFalse((self.folder / 'edit.data').exists())
        self.slot.ticket.verify()

    def test_old_environment(self):
        self.slot.key = ('other',)
        self.fallback()

    def test_worker_drive_directory_changed(self):
        self.recipe.directory = self.folder
        drive = 'Q:' if self.folder.drive.upper() != 'Q:' else 'R:'
        self.recipe.roots = frozenset([drive])
        self.build.environment['=' + drive.lower()] = drive + '/Elsewhere'
        self.fallback()

    def test_companion_change(self):
        (self.folder / REQUEST).write_bytes(b'UEPCM1\ntypes\n')
        self.fallback()

    def test_body_only_and_capacity(self):
        self.recipe.capacity = len(self.data) - 1
        self.fallback()

    def test_changed_include(self):
        self.source.write_bytes(self.data.replace(b'Score.h', b'Other.h'))
        self.fallback()

    def test_new_prefix_skips_the_old_provisional_job(self):
        self.source.write_bytes(self.data.replace(b'Score.h', b'Other.h'))
        self.build.pcm_companions = Mock(pending={self.folder: object()})
        self.assertFalse(dispatch_file(self.slot, self.build, self.source, self.folder, provisional=True))
        self.assertFalse(self.build.pcm_companions.pending)
        self.slot.dispatch.assert_not_called()
        self.assertIn(self.source, self.prefix.formal_only)
        self.assertTrue(dispatch_file(self.slot, self.build, self.source, self.folder))
        self.slot.dispatch.assert_called_once()

    def test_unavailable_or_busy(self):
        self.prefix.guard.check.side_effect = PermissionError('writer')
        self.fallback()

    def test_not_ready(self):
        self.prefix.guard = None
        self.fallback()
        self.parent.close.assert_not_called()

    def test_changed_after_dispatch(self):
        self.dispatch()
        self.source.write_bytes(self.data.replace(b'7', b'8'))
        with self.assertRaises(Changed):
            self.slot.ticket.verify()
        self.parent.close.assert_called_once()

    @unittest.skipUnless(os.name == "nt", "Win64 journal guard")
    def test_directory_created_before_optional_header(self):
        import errno
        header = self.folder / "Score.h"
        header.touch()
        new_dir = self.folder / "Generated"
        nested = new_dir / "V2" / "Optional.h"
        record = dict(version=1, paths=[], misses=[dict(path=str(nested), error=errno.ENOENT)])
        (self.folder / 'clone.obj.inputs').write_text(json.dumps(record), encoding='utf8')
        recipe = SimpleNamespace(source=self.source, header=header, directory=self.folder,
                                 tools=(), deps={self.source, header})
        info = self.folder.stat()
        stamp = ["volume", 42, info.st_dev, 1]
        with patch("BuildIncremental.dependency_names", return_value=recipe.deps), \
                patch("FilePrefix.journal", return_value=(stamp, (set(), {info.st_ino}))):
            guard = Guard(recipe, self.folder, {self.folder.drive: stamp})
            new_dir.mkdir()
            with self.assertRaisesRegex(ValueError, "new include candidate"):
                guard.check()
            self.assertFalse(nested.exists())

    def test_negative_and_journal_gap(self):
        guard = Guard.__new__(Guard)
        guard.mutable = {}
        guard.cursors = {'D:': [1]}
        guard.nodes = {'D:': {12: self.source}}
        guard.dirs = {'D:': {3: {self.folder / 'Optional.h'}}}
        with patch('FilePrefix.journal', return_value=([2], (set(), {3}))):
            guard.check()
            self.assertEqual(guard.cursors, {'D:': [2]})
            (self.folder / 'Optional.h').touch()
            with self.assertRaisesRegex(ValueError, 'new include candidate'):
                guard.check()
        with patch('FilePrefix.journal', return_value=([3], ({12}, set()))):
            with self.assertRaisesRegex(ValueError, 'input changed'):
                guard.check()
        with patch('FilePrefix.journal', side_effect=ValueError('journal gap')):
            with self.assertRaises(Changed):
                Ticket(self.parent, guard, self.source, self.data).verify()
        self.assertEqual(guard.cursors, {'D:': [2]})


@unittest.skipUnless(os.getenv("UECLING_TEST_FILE_PREFIX") == "1" and
                     os.getenv("UECLING_TEST_WORKER") and os.getenv("UECLING_TEST_CLONE_WORKER"),
                     "Needs the prefix-enabled Win64 Worker and an accessible NTFS journal")
class NativePrefixTests(unittest.TestCase):
    def test_real_module_variable_length_debug_and_header_invalidation(self):
        self.check_real_module(b'#include "Helper.h"\n', b'', [])

    def test_real_editor_branch_variable_length_debug_and_header_invalidation(self):
        self.check_real_module(b'#if WITH_EDITOR\n#include "Helper.h"\n', b'#endif\n', ['-DWITH_EDITOR=1'])

    def check_real_module(self, opening, closing, args):
        from BuildIncremental import Build, build_plan, digest, read_dependencies
        with tempfile.TemporaryDirectory() as tmp, FileClone() as normal, \
                patch.object(Build, 'typed_clones', True, create=True):
            root = Path(tmp).resolve()
            src = root / "Script files"
            src.mkdir()
            header = src / "Empty.h"
            header.write_bytes(b'#pragma once\n')
            (src / "module.modulemap").write_bytes(b'module Base { header "Base.h" export * }\n')
            (src / "Base.h").write_bytes(b'#pragma once\nconstexpr int N = 11;\n')
            helper = src / "Helper.h"
            helper.write_bytes(b'#include "Base.h"\n#define EXT 10\n')
            source = src / "Impl.cpp"
            source.write_bytes(opening + b'int F(){return N + EXT + 1;}\n' + closing)
            plan = root / "plan.json"
            worker = Path(os.environ['UECLING_TEST_CLONE_WORKER']).resolve()
            plan.write_text(json.dumps(dict(
                version=1, directory=str(src), cache=str(root / 'cache'),
                objects=[dict(id="Impl", source=source.name, include_dirs=["."],
                              header_module_map="module.modulemap",
                              arguments=["-std=c++20", "-gcodeview", "-g2", *args])],
                worker=os.environ["UECLING_TEST_WORKER"],
                win64_clone=dict(worker=str(worker), header=header.name, objects=["Impl"]))))
            log = []
            build_plan(plan, None, None, log.append, normal)
            source.write_bytes(source.read_bytes().replace(b'+ 1;', b'+ 2;'))
            reference = build_plan(plan, None, None, log.append, normal)["objects"]["Impl"]
            self.assertTrue(any("file clone Impl.obj" in msg for msg in log), log)
            cache, directory, flags, inventory, snapshot, main = normal.key
            self.assertTrue(main)
            # The cold module builder also lists the module's textual inputs.
            # Use the matching read-only compilation as the reference.
            deps = read_dependencies(Path(reference).parent / "dependencies.d", directory)
            service = PrefixService()
            try:
                build = SimpleNamespace(cache=cache, directory=directory, file_prefix=service,
                                        script_root=src, typed_clones=True, global_inputs=[], regular_files=(),
                                        hashes={str(source): digest(source)}, report=log.append,
                                        environment=os.environ.copy(), snapshot=lambda paths: snapshot)
                service.observe(build, worker, header, flags, inventory, source, deps)
                service.schedule(build)
                self.assertIsNotNone(service.future, service.notice)
                service.future.result(timeout=15)
                service.begin(build)
                for idx, change in enumerate((b'100005', b'4')):
                    folder = root / str(idx)
                    folder.mkdir()
                    edit = opening + b'int F(){return N + EXT + ' + change + b';}\n' + closing
                    source.write_bytes(edit)
                    build.hashes[str(source)] = digest(source)
                    dispatch_file(normal, build, source, folder)
                    self.assertIsNotNone(normal.ticket, log)
                    obj = folder / "Impl.obj"
                    actual = normal.receive(build, header, flags, source, obj, folder / "out.d", read_dependencies)
                    self.assertEqual(actual, deps, log)
                    self.assertIn(hashlib.md5(edit, usedforsecurity=False).digest(), obj.read_bytes())
                stamp = helper.stat()
                helper.write_bytes(helper.read_bytes().replace(b'EXT 10', b'EXT 12'))
                os.utime(helper, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
                self.assertFalse(dispatch_file(normal, build, source, root, provisional=True))
                self.assertIn(source, service.formal_only)
            finally:
                service.close()
