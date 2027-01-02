"""Real Windows shared-Worker tests. Set UECLING_TEST_WORKER to the paired executable."""
import ctypes as ct
import json
import mmap
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import uuid
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
if os.name == "nt":
    from FileLinker import CAPACITY, OFFSET, FileLinker, win
else:
    FileLinker = object


class Session(FileLinker):
    """Use the existing channel layout, addressing the compiler instead of LLD."""
    def prepare(self):
        self.close()
        name = "Local\\UEClingInterpreter-" + uuid.uuid4().hex
        self.memory = mmap.mmap(-1, OFFSET + 2 * CAPACITY, tagname=name + ".data", access=mmap.ACCESS_WRITE)
        for event in ("request", "reply", "stop"):
            handle = win.CreateEventW(None, event == "stop", False, name + "." + event)
            if not handle:
                raise ct.WinError(ct.get_last_error())
            self.events.append(handle)
        struct.pack_into("<i", self.memory, 0, 1)
        self.sequence = 0
        return name

    def open(self, directory, worker, mode="--notebook-shared-interpreter"):
        name = self.prepare()
        self.process = subprocess.Popen([worker, mode, name], cwd=directory,
                                        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                        stderr=None, creationflags=subprocess.CREATE_NO_WINDOW)

    def send(self, operation, **fields):
        self.sequence += 1
        packet = json.dumps(dict(operation=operation, **fields)).encode('utf-8')
        if len(packet) > CAPACITY:
            raise ValueError("Oversized SBP request")
        self.memory[OFFSET:OFFSET + len(packet)] = packet
        struct.pack_into("<ii", self.memory, 4, len(packet), self.sequence)
        if not win.SetEvent(self.events[0]):
            raise ct.WinError(ct.get_last_error())
        return self.receive(fields.get('script_parallel_checks', False))

    def receive(self, checking=False):
        deadline = time.monotonic() + 45
        while True:
            signal = win.WaitForSingleObject(self.events[1], 100)
            if signal == 0:
                break
            if self.process.poll() is not None:
                raise ValueError(f"SBP Worker exited with {self.process.returncode}")
            if signal != 258 or time.monotonic() > deadline:
                raise ValueError("Timed out waiting for the SBP Worker")
        length, sequence = struct.unpack_from("<ii", self.memory, 12)
        if not 0 < length <= CAPACITY or sequence != self.sequence:
            raise ValueError("Mismatched SBP response")
        data = self.memory[OFFSET + CAPACITY:OFFSET + CAPACITY + length]
        if checking and data[:1] == b'[':
            service = getattr(self, 'checker', None)
            checked = service.send('check_script_paths', paths=data.decode(), jobs=3) if service else {}
            packet = json.dumps(checked).encode()
            self.memory[OFFSET:OFFSET + len(packet)] = packet
            struct.pack_into("<ii", self.memory, 4, len(packet), self.sequence)
            if not win.SetEvent(self.events[0]):
                raise ct.WinError(ct.get_last_error())
            return self.receive(checking)
        return json.loads(data)


class ChildSession(Session):
    """Use the same template and attach protocol as the Editor."""
    def clone(self, parent):
        reply = parent.send('clone', channel=self.prepare())
        if not reply['ok']:
            raise ValueError(reply)
        self.handle = int(reply['process_handle'])
        self.process = self

    def poll(self):
        import _winapi
        code = _winapi.GetExitCodeProcess(self.handle)
        self.returncode = None if code == _winapi.STILL_ACTIVE else code
        return self.returncode

    def close(self):
        if self.process is self:
            import _winapi
            win.SetEvent(self.events[2])
            win.WaitForSingleObject(self.handle, 2000)
            _winapi.CloseHandle(self.handle)
            self.process = None
        super().close()


KEY = '1' * 64
SCRIPT = '''#include <used.h>
#if __has_include(<maybe.h>)
constexpr int N = 9;
#else
constexpr int N = 0;
#endif
extern "C" int probe() { return VALUE + N; }
'''


@unittest.skipUnless(os.name == 'nt' and os.getenv('UECLING_TEST_WORKER'), 'Needs a paired Win64 script compiler')
class ScriptArtifacts(unittest.TestCase):
    def setUp(self):
        self.folder = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.worker = Path(os.environ['UECLING_TEST_WORKER']).resolve(strict=True)
        self.high, self.low = self.folder / 'early', self.folder / 'late'
        self.high.mkdir()
        self.low.mkdir()
        self.header = self.low / 'used.h'
        self.header.write_text('#define VALUE 1\n')
        self.args = ['-std=c++20', '-I' + str(self.high), '-I' + str(self.low)]

    def start(self, enabled=True, libraries=None):
        channel = self.enterContext(Session())
        channel.open(self.folder, self.worker)
        reply = channel.send('create', arguments=self.args, record_script_inputs=True)
        self.assertTrue(reply['ok'], reply)
        tag = uuid.uuid4().hex.upper()
        reply = channel.send('attach', directory=str(self.folder / tag), libraries=libraries or [],
                             script_blueprint=enabled)
        self.assertTrue(reply['ok'], reply)
        return channel, tag

    def compile(self, code=SCRIPT, enabled=True):
        channel, tag = self.start(enabled)
        reply = channel.send('process', script_key=KEY, code=code)
        self.assertTrue(reply['ok'], reply)
        channel.close()
        return tag, reply

    def receipt(self):
        tag, reply = self.compile()
        self.assertRegex(reply.get('script_proof', ''), r'^[0-9a-fA-F]{64}$', str(reply))
        return dict(previous=tag, script_key=KEY, script_proof=reply['script_proof'])

    def test_restart_equal_stamp_and_negative_probes(self):
        fields = self.receipt()
        channel, _ = self.start()
        verify = lambda: channel.send('check_script_inputs', **fields)
        self.assertTrue(verify()['match'])
        data = self.header.read_bytes()
        stamp = self.header.stat().st_mtime_ns
        self.header.write_bytes(data.replace(b'1', b'2'))
        os.utime(self.header, ns=(stamp, stamp))
        self.assertFalse(verify()['match'])
        self.header.write_bytes(data)
        self.assertTrue(verify()['match'])
        for name in ('maybe.h', 'used.h'):
            shadow = self.high / name
            shadow.write_text('#define VALUE 7\n')
            result = verify()
            self.assertFalse(result['match'], name)
            self.assertEqual(result['reason'], 'new-include')
            shadow.unlink()
        self.header.unlink()
        self.assertFalse(verify()['match'])
        # A miss must leave the session usable for a real compilation.
        self.assertTrue(channel.send('process', code='int next() {return 17;}')['ok'])

    def test_large_input_set_keeps_ordered_diagnostics_and_batch_deduplication(self):
        # Each late header also contributes a negative lookup in the first
        # search directory. Exercise large realistic manifests with real receipts.
        names = [f'include_{i:03d}.h' for i in range(160)]
        for name in names:
            (self.low / name).write_text('// A\n')
        self.header.write_text('#define VALUE 1\n' + ''.join(f'#include <{name}>\n' for name in names))
        fields = self.receipt()
        tag = fields['previous']
        paths = json.loads((self.folder / tag / (tag + '-Cell1.sbp-inputs')).read_bytes())['paths']
        self.assertGreaterEqual(len(paths), 256)
        channel, _ = self.start()

        def verify():
            return channel.send('check_script_inputs', **fields)

        one = verify()
        self.assertTrue(one['match'], one)
        self.assertEqual(one['input_count'], len(paths))
        twice = channel.send('check_script_inputs', members=[fields, fields])
        self.assertTrue(twice['match'], twice)
        self.assertEqual(twice['input_count'], len(paths))
        changed = self.low / names[-1]
        shadow = self.high / names[0]
        stamp = changed.stat().st_mtime_ns
        changed.write_text('// B\n')
        os.utime(changed, ns=(stamp, stamp))
        self.assertEqual(verify()['reason'], 'changed-input')
        shadow.touch()
        expected = {changed: 'changed-input', shadow: 'new-include'}
        first = next((i, expected[Path(p)]) for i, (p, _, _) in enumerate(paths, 1) if Path(p) in expected)
        for _ in range(3):
            result = verify()
            self.assertEqual((result['input_count'], result['reason']), first)
        changed.write_text('// A\n')
        self.assertEqual(verify()['reason'], 'new-include')
        shadow.unlink()
        self.assertTrue(verify()['match'])

    def test_template_child_checks_inputs_before_parsing_code(self):
        # A test using a standalone interpreter missed a crash when the
        # child started file-check threads before its first parse. Exercise
        # both receipt capture and validation in real children.
        body = ''.join(f'#if __has_include(<absent{i}.h>)\n#error missing\n#endif\n' for i in range(384))
        self.header.write_text(body + '#define VALUE 1\n')
        with Session() as parent:
            parent.open(self.folder, self.worker, '--notebook-interpreter-template')
            self.assertTrue(parent.send('create', arguments=self.args, controller_pid=os.getpid(),
                                        record_script_inputs=True)['ok'])
            fields = None
            for i in range(3):
                with ChildSession() as child:
                    child.clone(parent)
                    tag = uuid.uuid4().hex.upper()
                    attached = child.send('attach', directory=str(self.folder / tag),
                                          libraries=[], script_blueprint=True)
                    self.assertTrue(attached['ok'], attached)
                    if fields:
                        checked = child.send('check_script_inputs', **fields)
                        self.assertTrue(checked['match'], checked)
                        self.assertGreater(checked['input_count'], 512)
                    made = child.send('process', script_key=KEY, code=SCRIPT.replace('VALUE +', f'{i} + VALUE +'))
                    self.assertTrue(made['ok'], made)
                    fields = dict(previous=tag, script_key=KEY, script_proof=made['script_proof'])

    def test_clone_checks_paths_via_idle_linker_and_falls_back(self):
        # A non-cloned linker handles batches. An unavailable linker never
        # authorizes reuse, and no thread may be started in the clone.
        self.header.write_text(''.join(f'#if __has_include("n{i}.h")\n#error shadow\n#endif\n'
                                       for i in range(412)) + '#define VALUE 1\n')
        parent = self.enterContext(Session())
        parent.open(self.folder, self.worker, '--notebook-interpreter-template')
        self.assertTrue(parent.send('create', arguments=self.args, controller_pid=os.getpid(),
                                    record_script_inputs=True)['ok'])
        linker = self.enterContext(Session())
        linker.open(self.folder, self.worker, '--notebook-artifact-linker')
        proof = None
        for i in range(3):
            with ChildSession() as child:
                child.clone(parent)
                child.checker = linker if i != 1 else None
                tag = uuid.uuid4().hex.upper()
                self.assertTrue(child.send('attach', directory=str(self.folder / tag),
                                           libraries=[], script_blueprint=True)['ok'])
                if proof:
                    def verify():
                        return child.send('check_script_inputs', members=[proof, proof],
                                          script_parallel_checks=True)

                    hit = verify()
                    self.assertTrue(hit['match'], hit)
                    self.assertEqual(hit['script_check_failed'], i == 1)
                    self.assertEqual(hit['script_parallel_paths'] > 384, i == 2)
                    changed = self.high / 'n317.h'
                    changed.touch()
                    try:
                        self.assertEqual(verify()['reason'], 'new-include')
                        if child.checker:
                            self.check_invalid_replies(linker, verify)
                    finally:
                        changed.unlink()
                    data, stat = self.header.read_bytes(), self.header.stat()
                    self.header.write_bytes(data.replace(b'VALUE 1', b'VALUE 2'))
                    os.utime(self.header, ns=(stat.st_atime_ns, stat.st_mtime_ns))
                    self.assertEqual(verify()['reason'], 'changed-input')
                    self.header.write_bytes(data)
                    self.assertTrue(verify()['match'])
                result = child.send('process', script_key=KEY, code=SCRIPT,
                                    script_parallel_checks=True)
                self.assertTrue(result['ok'], result)
                self.assertEqual(result['script_check_failed'], i == 1)
                self.assertEqual(result['script_parallel_paths'] > 384, i != 1)
                proof = dict(previous=tag, script_key=KEY, script_proof=result['script_proof'])

    def check_invalid_replies(self, linker, verify):
        # A reply for a different batch or a bad index must force serial
        # checks, never a cache hit.
        send = linker.send

        def invalid_check(operation, **fields):
            response = send(operation, **fields)
            count = len(json.loads(fields['paths']))
            if fault == 'digest':
                return dict(response, checked='0' * 64, first_mismatch=count)
            return dict(response, first_mismatch=count + 1)

        for fault in ('digest', 'index'):
            with self.subTest(fault=fault), patch.object(linker, 'send', invalid_check):
                miss = verify()
                self.assertFalse(miss['match'], miss)
                self.assertEqual(miss['reason'], 'new-include')
                self.assertTrue(miss['script_check_failed'], miss)
                self.assertEqual(miss['script_parallel_paths'], 0)

    def test_module_warm_edit_rechecks_inputs_and_keeps_normal_parse(self):
        self.check_module_warm_edit(False)

    def test_prebuilt_dependency_can_become_a_direct_import(self):
        self.check_module_warm_edit(True)

    def test_primed_template_preserves_initializers_and_recovers(self):
        self.check_module_warm_edit(False, templates=True)

    def assert_linked_probe(self, reply, before, after, extra=None):
        """Run the actual COFF output without pinning the DLL in the test runner."""
        with Session() as linker:
            linker.open(self.folder, self.worker, '--notebook-artifact-linker')
            linked = linker.send('link', arguments=reply['arguments'])
            self.assertTrue(linked['ok'], linked)
        path = next(x[5:] for x in reply['arguments'] if x.startswith('/out:'))
        script = """import ctypes, json, sys
dll = ctypes.CDLL(sys.argv[1])
before = dll.Probe()
dll.UEClingNotebookInitialize.restype = None
dll.UEClingNotebookInitialize()
print(json.dumps([before, dll.Probe(), dll.ReadExtra() if hasattr(dll, 'ReadExtra') else None]))
"""
        output = subprocess.check_output([sys.executable, '-c', script, path], timeout=15)
        self.assertEqual(json.loads(output), [before, after, extra])

    def test_range_with_both_iterator_bodies_already_in_pcm(self):
        self.check_module_warm_edit(False, templates=True, in_pcm=True)

    def test_dynamic_header_initialization_survives_partial_warmup(self):
        self.check_module_warm_edit(False, templates=True, prefix_init=True)

    def check_module_warm_edit(self, indirect, templates=False, in_pcm=False, prefix_init=False):
        # Keep this self contained. No Unreal installation or project PCM is
        # required. Only the current prebuilt module map may provide names.
        from BuildIncremental import write_response
        source = self.low / 'CoreMinimal.h'
        include = '#include "UObject/Object.h"\n' if indirect else ''
        source.write_text(include + '#pragma once\n#define FROM_CORE 7\ntemplate<class T> struct Box { T V; };\n')
        module = 'UECore' if templates else 'Fixture'
        if templates:
            # A complete specialization in the PCM, with member bodies that
            # are first requested by the consumer. No UE installation needed.
            source.write_text('''#pragma once
extern "C" __declspec(dllimport) int __cdecl atoi(const char*);
struct Default {};
template<class T, class Allocator = Default> struct TArray {
    T Values[2];
    const T* begin() const { return Values; }
    const T* end() const { return Values + 2; }
    int scale(T x) const { return x * 3; }
};
static_assert(sizeof(TArray<int>) == 2*sizeof(int));
''')
            if in_pcm:
                # Force the header itself to use begin/end. No new method
                # instantiation for either is required by the script.
                with source.open('a') as f:
                    f.write('inline bool HasValues(const TArray<int>& a) { return a.begin() != a.end(); }\n'
                            'struct Other {};\n'
                            'inline bool HasOther(const TArray<double, Other>& a) { return a.begin() != a.end(); }\n')
        obj = self.low / 'UObject' / 'Object.h'
        obj.parent.mkdir()
        obj.write_text('#pragma once\n#define HEADER_BONUS 0\n')
        if prefix_init:
            # Header-side initialization must be retained exactly once even
            # when the header and the method are parsed in separate PTUs.
            obj.write_text('#pragma once\nint Initialized;\n'
                           'struct Start { Start() { ++Initialized; } };\nStart Boot;\n')
        mod = self.low / 'fixture.modulemap'
        dependency = 'module Prerequisite { header "UObject/Object.h" export * }\n' if indirect else ''
        mod.write_text(dependency + 'module ' + module + ' { header "CoreMinimal.h" export * }\n')
        unit = self.folder / 'use.cpp'
        unit.write_text('#include "CoreMinimal.h"\n' + ('TArray<int>' if templates else 'Box<int>') + ' Value;\n')
        flags = [*self.args, '-fmodules', '-fcxx-modules', '-fno-delayed-template-parsing',
                 '-fmodule-map-file=' + mod.as_posix()]
        rsp = self.folder / 'module.rsp'
        cache = self.folder / 'cache'
        write_response(rsp, ['clang', *flags, '-fmodules-cache-path=' + cache.as_posix(),
                             '-fsyntax-only', unit.as_posix()])
        made = subprocess.run([self.worker, '--compile-only', rsp], cwd=self.folder,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        self.assertEqual(made.returncode, 0, made.stdout)
        pcm, = cache.rglob(module + '-*.pcm')
        flags.extend(['-fno-implicit-modules', '-fmodule-file=' + module + '=' + str(pcm)])
        if indirect:
            other, = cache.rglob('Prerequisite-*.pcm')
            flags.append('-fmodule-file=Prerequisite=' + str(other))
        prefix = ('#include "CoreMinimal.h"\n#include "UObject/Object.h"\n'
                  '#ifdef UECLING_SBP_CONTAINER_PCM\n#pragma clang module import UESBPContainerTemplates\n'
                  '#endif\n#pragma clang diagnostic error "-Wreturn-type"\n')
        body = 'extern "C" int Probe() { return Box<int>{FROM_CORE}.V + 2; }\n'
        if templates:
            body = ('extern "C" int Probe() { const TArray<int> values{{3, 5}}; int result = 0; '
                    'for (auto v : values) result += values.scale(v); return result + 2; }\n')
        if in_pcm:
            body = ('class Panel { public: static int Count() { const TArray<int> values{{3, 5}}; '
                    'const TArray<double, Other> custom{{1, 2}}; int result = 0; '
                    'for (auto x : custom) result += int(x); '
                    'for (auto v : values) result += values.scale(v); return result + 2; } };\n'
                    'extern "C" int Probe() { return Panel::Count(); }\n')
        context = '7' * 64
        if prefix_init:
            body = body.replace('return result + 2;', 'return result + 2 + 100 * Initialized;')
        elif templates:
            body = body.replace('int result = 0;', 'int result = HEADER_BONUS;')

        def create(**fields):
            parent = self.enterContext(Session())
            parent.open(self.folder, self.worker, '--notebook-interpreter-template')
            reply = parent.send('create', arguments=flags, controller_pid=os.getpid(),
                                record_script_inputs=True, **fields)
            return parent, reply

        def child(parent):
            session = self.enterContext(ChildSession())
            session.clone(parent)
            tag = uuid.uuid4().hex.upper()
            reply = session.send('attach', directory=str(self.folder / tag), libraries=[], script_blueprint=True)
            self.assertTrue(reply['ok'], reply)
            return session, tag

        ordinary, opened = create()
        self.assertTrue(opened['ok'], opened)
        self.assertEqual(opened['script_edit_revision'], 1, opened)
        first, tag = child(ordinary)
        result = first.send('process', script_key=KEY, code=prefix + body, script_context=context,
                            script_template_warm=templates)
        self.assertTrue(result['ok'], result)
        plan = result['script_warm_plan']
        expected = ['Prerequisite'] if indirect else []
        self.assertEqual(plan['modules'], [module, *expected])
        self.assertEqual(plan['via_dependency'], expected)
        proof = dict(previous=tag, script_key=KEY, script_proof=result['script_proof'])
        warm, opened = create(script_warm_plan=plan)
        self.assertEqual(opened.get('script_warm_ready'), len(plan["modules"]), opened)
        self.assertEqual(opened.get('script_warm_via_dependency'), len(expected))
        if templates:
            base = 29 if in_pcm else 26
            initialized = base + (100 if prefix_init else 0)
            self.assert_linked_probe(result, base, initialized)
        if prefix_init:
            # If Clang cannot preserve the initializer table, only the
            # template component is discarded. The module is still usable.
            self.assertTrue(opened.get('script_template_skipped'), opened)
            self.assertNotIn('script_templates_ready', opened)
        elif templates:
            self.assertGreater(opened.get('script_templates_ready', 0), 0, opened)
            self.assertEqual(opened.get('script_ranges_ready'), 1)
            hints = plan['templates']
            if in_pcm:
                # The scale method still requires instantiation. Both
                # default iterator declarations should also be in the
                # plan. The custom allocator must not synthesize a range.
                self.assertEqual(len(hints['decls']), 3, hints)
            for field, value in [('headers', prefix + '#error arbitrary input\n'), ('initializers', '0' * 64),
                                 ('decls', [['UECore', '0' * 64, 1]]),
                                 ('decls', [[module, hints['decls'][0][1], 1 << 32]])]:
                with self.subTest(invalid=field, value=value):
                    invalid = dict(plan, templates=dict(hints, **{field: value}))
                    other, fallback = create(script_warm_plan=invalid)
                    self.assertTrue(fallback.get('ok') and fallback.get('script_template_skipped'), fallback)
                    self.assertNotIn('script_templates_ready', fallback)
                    other.close()
            # A new dynamic initializer in the second PTU must use an
            # unsplit compile, with a fresh proof, in this same child.
            worker, _ = child(warm)
            self.assertTrue(worker.send('check_script_inputs', **proof)['match'])
            extra = 'int Extra = Probe();\nextern "C" int ReadExtra() { return Extra; }\n'
            retry = worker.send('process', code=prefix + body + extra,
                                script_key='4' * 64, script_context=context,
                                script_delta=True, script_template_warm=True)
            self.assertTrue(retry.get('ok') and retry.get('script_template_fallback'), retry)
            self.assertNotIn('script_template_hits', retry)
            self.assertTrue(retry.get('script_proof'))
            worker.close()
            self.assert_linked_probe(retry, base, initialized, initialized)
            self.check_new_specialization(child, warm, proof, prefix, body, context, base)

            # A header can shadow the verified include between the input
            # check and code generation. Another child must recover below.
            worker, _ = child(warm)
            self.assertTrue(worker.send('check_script_inputs', **proof)['match'])
            shadow = self.high / 'CoreMinimal.h'
            shadow.write_text('#error New search result after check\n')
            try:
                stale = worker.send('process', code=prefix + body, script_key=KEY,
                                    script_delta=True, script_context=context, script_template_warm=True)
                self.assertFalse(stale['ok'], stale)
                self.assertNotIn('arguments', stale)
                self.assertNotIn('script_proof', stale)
            finally:
                shadow.unlink()
                worker.close()
        for case in ('same', 'unverified', 'invalidated', 'different-context', 'full', 'new-prefix'):
            with self.subTest(case=case):
                worker, _ = child(warm)
                if case != 'unverified':
                    self.assertTrue(worker.send('check_script_inputs', **proof)['match'])
                if case == 'invalidated':
                    stale = dict(proof, script_proof='0' * 64)
                    self.assertFalse(worker.send('check_script_inputs', **stale)['match'])
                text = ('\n' if case == 'new-prefix' else '') + prefix + body.replace('+ 2', '+ 8')
                reply = worker.send('process', code=text, script_key='2' * 64,
                                    script_context=('3' * 64 if case == 'different-context' else context),
                                    script_delta=case != 'full', script_template_warm=templates)
                self.assertTrue(reply['ok'], reply)
                self.assertTrue(reply.get('script_proof'), reply)
                self.assertEqual(reply.get('script_warm_hits', 0), len(plan['modules']) if case == 'same' else 0)
                self.assertEqual('script_template_hits' in reply, templates and not prefix_init and case == 'same')
                self.assertEqual(reply.get('script_warm_via_dependency', 0), len(expected) if case == 'same' else 0)
                worker.close()
                if templates and case in ('same', 'full'):
                    self.assert_linked_probe(reply, base + 6, initialized + 6)
        if templates and not prefix_init and not in_pcm:
            self.check_relearn_after_header_edit(create, child, warm, proof, prefix + body, obj, context, base)
        # A lookup that starts finding a different file must not be hidden by
        # a module loaded in the parent. Failed verification clears any hit.
        shadow = self.high / 'CoreMinimal.h'
        shadow.write_text('#error The earlier include directory is visible\n')
        changed, _ = child(warm)
        self.assertFalse(changed.send('check_script_inputs', **proof)['match'])
        rejected = changed.send('process', code=prefix + body, script_key=KEY,
                                script_context=context, script_delta=True)
        self.assertFalse(rejected['ok'], rejected)
        self.assertIn('earlier include directory', rejected['diagnostics'])
        for invalid in (['Missing'], [module], ['Prerequisite', 'Prerequisite']):
            self.assertFalse(create(script_warm_plan=dict(plan, via_dependency=invalid))[1]['ok'])
        if indirect:
            self.assertFalse(create(script_warm_plan=dict(plan, modules=list(reversed(plan['modules']))))[1]['ok'])
        self.assertFalse(create(script_warm_plan=dict(plan, modules=['Missing']))[1]['ok'])
        self.assertFalse(create(script_warm_plan=dict(plan, modules=[module, module]))[1]['ok'])

    def check_relearn_after_header_edit(self, create, child, warm, proof, code, header, context, base):
        # Neither the generated source nor the method context changes. The
        # previous prefix must be discarded even when the new DLL is valid.
        original, stat = header.read_bytes(), header.stat()
        try:
            header.write_bytes(original.replace(b'BONUS 0', b'BONUS 7'))
            os.utime(header, ns=(stat.st_atime_ns, stat.st_mtime_ns))
            worker, generation = child(warm)
            miss = worker.send('check_script_inputs', **proof)
            self.assertFalse(miss['match'], miss)
            self.assertFalse(miss['script_warm_verified'], miss)
            full = worker.send('process', code=code, script_key=KEY, script_context=context,
                               script_template_warm=True, script_delta=False)
            worker.close()
            self.assertTrue(full['ok'], full)
            self.assertNotIn('script_warm_hits', full)
            self.assert_linked_probe(full, base + 7, base + 7)
            updated = dict(previous=generation, script_key=KEY, script_proof=full['script_proof'])
            fresh, ready = create(script_warm_plan=full['script_warm_plan'])
            self.assertGreater(ready.get('script_templates_ready', 0), 0, ready)
            for parent, expected in ((warm, False), (fresh, True)):
                worker, _ = child(parent)
                checked = worker.send('check_script_inputs', **updated)
                self.assertTrue(checked['match'], checked)
                self.assertEqual(checked['script_warm_verified'], expected, checked)
                reply = worker.send('process', code=code.replace('+ 2;', '+ 3;'), script_key='7' * 64,
                                    script_context=context, script_template_warm=True, script_delta=True)
                worker.close()
                self.assertTrue(reply['ok'], reply)
                self.assertEqual('script_template_hits' in reply, expected)
                self.assert_linked_probe(reply, base + 8, base + 8)
        finally:
            header.write_bytes(original)
            os.utime(header, ns=(stat.st_atime_ns, stat.st_mtime_ns))

    def check_new_specialization(self, child, warm, proof, prefix, body, context, base):
        # One parent, three edits. First use a new specialization and an
        # imported routine, then remove them and bring them back.
        added = ('const TArray<long long> more{{4, 7}}; '
                 'for (auto v : more) result += more.scale(v); '
                 'return result + 2 + atoi("13");')
        extra = (4 + 7) * 3 + 13
        for i, offset in enumerate((extra, 0, extra)):
            with self.subTest(edit=i):
                worker, _ = child(warm)
                self.assertTrue(worker.send('check_script_inputs', **proof)['match'])
                text = body.replace('return result + 2;', added) if offset else body
                output = worker.send('process', code=prefix + text, script_key=('5' if offset else '6') * 64,
                                     script_delta=True, script_context=context, script_template_warm=True)
                worker.close()
                self.assertTrue(output['ok'], output)
                self.assertTrue(output.get('script_template_hits'), output)
                self.assertTrue(output.get('script_proof'), output)
                obj = next(Path(x) for x in output['arguments'] if x.endswith('.obj'))
                self.assertEqual(b'__imp_atoi\0' in obj.read_bytes(), bool(offset))
                self.assert_linked_probe(output, base + offset, base + offset)

    def test_partial_capture_rechecks_previous_binary_proof(self):
        binary = self.low / 'binary.pcm'
        binary.write_bytes(b'AAAA')
        self.header.write_text('#if !__has_include(<binary.pcm>)\n#error missing\n#endif\n#define VALUE 1\n')
        fields = self.receipt()
        tag = fields['previous']
        old = json.loads((self.folder / tag / (tag + '-Cell1.sbp-inputs')).read_bytes())
        old_row, = [r for r in old['paths'] if Path(r[0]) == binary]
        self.assertTrue(old_row[2])

        def capture(channel, new_tag):
            reply = channel.send('process', script_key='2' * 64, code=SCRIPT.replace('VALUE +', '1 + VALUE +'))
            self.assertTrue(reply['ok'], reply)
            self.assertTrue(reply['script_proof'])
            saved = json.loads((self.folder / new_tag / (new_tag + '-Cell1.sbp-inputs')).read_bytes())
            row, = [r for r in saved['paths'] if Path(r[0]) == binary]
            channel.close()
            return reply['capture_binary_usn_hits'], row

        channel, new_tag = self.start()
        check = channel.send('check_script_inputs', **fields)
        self.assertTrue(check['match'])
        hits, row = capture(channel, new_tag)
        self.assertEqual(row, old_row)
        self.assertEqual(hits, check['binary_usn_hits'])

        # An invalid later member, or a failed second check in the same
        # child, must not leak any validation from the first successful hit.
        bad = dict(fields, script_proof='0' * 64)
        for rejected in (bad, dict(members=[fields, bad])):
            channel, new_tag = self.start()
            self.assertTrue(channel.send('check_script_inputs', **fields)['match'])
            self.assertFalse(channel.send('check_script_inputs', **rejected)['match'])
            self.assertEqual(capture(channel, new_tag), (0, old_row))

        with patch.dict(os.environ, UECLING_NO_SBP_INPUT_USN='1'):
            channel, new_tag = self.start()
        self.assertTrue(channel.send('check_script_inputs', **fields)['match'])
        self.assertEqual(capture(channel, new_tag), (0, old_row))

        channel, new_tag = self.start()
        check = channel.send('check_script_inputs', members=[fields, fields])
        self.assertTrue(check['match'])
        with binary.open('r+b'):
            hits, row = capture(channel, new_tag)
        self.assertEqual(row, old_row)
        if binary in map(Path, old.get('binary_usn', {})):
            self.assertLess(hits, check['binary_usn_hits'])

        # Change after the old image was validated, preserving mtime and
        # length. The next receipt must describe the newly read bytes.
        channel, new_tag = self.start()
        check = channel.send('check_script_inputs', members=[fields, fields])
        self.assertTrue(check['match'])
        before = binary.stat()
        binary.write_bytes(b'BBBB')
        os.utime(binary, ns=(before.st_atime_ns, before.st_mtime_ns))
        hits, row = capture(channel, new_tag)
        self.assertNotEqual(row[2], old_row[2])
        if binary in map(Path, old.get('binary_usn', {})):
            self.assertLess(hits, check['binary_usn_hits'])
        next_channel, _ = self.start()
        self.assertEqual(next_channel.send('check_script_inputs', **fields)['reason'], 'changed-input')

    def test_binary_usn_is_optional_and_never_masks_a_same_stamp_change(self):
        binary = self.low / 'binary.pcm'
        binary.write_bytes(b'AAAA')
        self.header.write_text('#if !__has_include(<binary.pcm>)\n#error missing\n#endif\n#define VALUE 1\n')
        fields = self.receipt()
        tag = fields['previous']
        path = self.folder / tag / (tag + '-Cell1.sbp-inputs')
        manifest = json.loads(path.read_bytes())
        stamps = manifest.get('binary_usn', {})
        # The same test also runs without permission to read the journal.
        self.assertTrue(all(Path(p).suffix.lower() in ('.lib', '.pcm') for p in stamps))
        self.assertIn(binary, [Path(p) for p, _, _ in manifest['paths']])
        enabled, _ = self.start()
        with patch.dict(os.environ, UECLING_NO_SBP_INPUT_USN='1'):
            fallback, _ = self.start()
            legacy = self.receipt()

        def check(channel, item=fields):
            return channel.send('check_script_inputs', **item)

        self.assertTrue(check(enabled)['match'])
        self.assertEqual(check(enabled)['binary_usn_hits'], len(stamps))
        self.assertEqual(check(fallback)['binary_usn_hits'], 0)
        self.assertTrue(check(fallback)['match'])
        self.assertTrue(check(enabled, legacy)['match'])
        self.assertEqual(check(enabled, legacy)['binary_usn_hits'], 0)
        # A writer precludes stamp reuse even when it has not changed any bytes.
        with binary.open('r+b'):
            busy = check(enabled)
            if str(binary) in stamps:
                self.assertLess(busy['binary_usn_hits'], len(stamps))
        before = binary.stat()
        binary.write_bytes(b'BBBB')
        os.utime(binary, ns=(before.st_atime_ns, before.st_mtime_ns))
        for channel, receipt in ((enabled, fields), (fallback, fields), (enabled, legacy)):
            self.assertEqual(check(channel, receipt)['reason'], 'changed-input')
        binary.write_bytes(b'AAAA')
        restored = check(enabled)
        self.assertTrue(restored['match'])
        if str(binary) in stamps:
            self.assertLess(restored['binary_usn_hits'], len(stamps))
        # The optional field must also be covered by the original proof.
        manifest['binary_usn'] = {str(binary): 'wrong'}
        path.write_text(json.dumps(manifest))
        self.assertEqual(check(enabled)['reason'], 'manifest-hash')

    def test_bad_receipt_and_link_graph(self):
        fields = self.receipt()
        channel, _ = self.start()
        for override in (dict(script_key='4' * 64), dict(previous='../wrong'),
                         dict(script_proof='f' * 64), dict(previous='0' * 32)):
            self.assertFalse(channel.send('check_script_inputs', **{**fields, **override})['match'])
        other, _ = self.start(libraries=[str(self.folder / 'extra.lib')])
        self.assertFalse(other.send('check_script_inputs', **fields)['match'])
        tag = fields['previous']
        path = self.folder / tag / (tag + '-Cell1.sbp-inputs')
        path.write_bytes(b'{}')
        self.assertFalse(channel.send('check_script_inputs', **fields)['match'])

    def test_batch_checks_every_member_once_per_request(self):
        first, second = self.receipt(), self.receipt()
        channel, _ = self.start()
        one = channel.send('check_script_inputs', **first)
        verify = lambda *items: channel.send('check_script_inputs', members=list(items))
        both = verify(first, second)
        self.assertTrue(both['match'], both)
        self.assertEqual(one['input_count'], both['input_count'])
        self.assertFalse(verify(first, {**second, 'script_key': 'f' * 64})['match'])
        self.assertFalse(verify(first)['match'])
        self.assertFalse(verify(*([second] * 9))['match'])
        self.header.write_text('#define VALUE 2\n')
        third = self.receipt()
        self.assertFalse(verify(first, second)['match'])
        self.assertTrue(channel.send('check_script_inputs', **third)['match'])
        self.assertEqual(verify(third, second)['reason'], 'inconsistent-input')

    def test_scoped_batch_link_and_init(self):
        # Same private state, inline helper, template and exported method
        # spellings. An unscoped COMDAT will read the other script's values.
        code = '''
static int Count;
template<class T> struct Same {
  __declspec(noinline) static int Next() { static int Local = 1; return ++Count + Local++; }
};
struct Init { Init() { Count = VALUE; } };
static Init State;
extern "C" int Helper() asm("SameHelper");
struct Virtual { virtual int Run() { return Same<int>::Next(); } };
__declspec(noinline) int Invoke(Virtual* p) { return p->Run(); }
extern "C" int Helper() { Virtual v; return Invoke(&v); }
extern "C" int UEClingMethod_Same() { return Helper(); }
'''
        units = []
        for index in range(8):
            channel, tag = self.start()
            scope = '%032x' % (index + 1)
            result = channel.send('process', code=code.replace('VALUE', str(index * 30)),
                                  script_key=KEY, script_scope=scope)
            self.assertTrue(result['ok'], result)
            self.assertEqual(result.get('script_prefix'), 'UECSBP_' + scope + '_')
            self.assertTrue(result.get('script_proof'))
            units.append(result)
            channel.close()

        args = list(units[0]['arguments'])
        for unit in units[1:]:
            args.extend(x for x in unit['arguments'] if x.endswith('.obj'))
        with Session() as linker:
            linker.open(self.folder, self.worker, '--notebook-artifact-linker')
            result = linker.send('link', arguments=args)
            self.assertTrue(result['ok'], result)
        # Use a disposable process so its loaded DLL never pins the test tree.
        path = next(x[5:] for x in args if x.startswith('/out:'))
        probe = """import ctypes as c, sys
image = c.CDLL(sys.argv[1])
assert not hasattr(image, 'UEClingMethod_Same')
assert not hasattr(image, 'SameHelper')
calls=[]
for i in range(8):
    prefix='UECSBP_%032x_' % (i+1)
    assert hasattr(image,prefix+'SameHelper')
    init=getattr(image,prefix+'UEClingNotebookInitialize')
    init.restype=None
    init()
    calls.append(getattr(image,prefix+'UEClingMethod_Same'))
for k in range(4):
    for i in reversed(range(8)):
        actual=calls[i]()
        assert actual==i*30+2+2*k, (k,i,actual)
"""
        subprocess.run([sys.executable, '-c', probe, path], check=True, timeout=15)

        # A different group may use all or part of the same object set.
        # The link plan must come from the current session, even if no
        # script in this session needs to be compiled.
        other, current = self.start()
        plan = other.send('script_link_plan')
        self.assertTrue(plan['ok'], plan)
        args = plan['arguments']
        target = next(arg[5:] for arg in args if arg.startswith('/out:'))
        self.assertEqual(Path(target).parent, self.folder / current)
        self.assertFalse(Path(target).exists())
        objects = [arg for unit in units for arg in unit['arguments'] if arg.endswith('.obj')]
        slot, = (i for i, arg in enumerate(args) if arg.endswith('.obj'))
        self.assertFalse(Path(args[slot]).exists())
        args[slot:slot + 1] = list(reversed(objects))
        with Session() as linker:
            linker.open(self.folder, self.worker, '--notebook-artifact-linker')
            result = linker.send('link', arguments=args)
            self.assertTrue(result['ok'], result)
        subprocess.run([sys.executable, '-c', probe, target], check=True, timeout=15)

    def test_scoping_is_private_to_sbp(self):
        ordinary, _ = self.start(False)
        self.assertFalse(ordinary.send('script_link_plan')['ok'])
        pending, _ = self.start()
        self.assertTrue(pending.send('process', code=SCRIPT, script_key=KEY)['ok'])
        self.assertFalse(pending.send('script_link_plan')['ok'])
        for enabled, scope in ((False, '0' * 32), (True, 'bad-name')):
            channel, _ = self.start(enabled)
            result = channel.send('process', script_scope=scope, code=SCRIPT)
            self.assertFalse(result['ok'])

    def test_time_macros_and_notebook_do_not_publish(self):
        for token in ('__DATE__', '__TIME__', '__TIMESTAMP__'):
            _, reply = self.compile('const char *t = ' + token + ';')
            self.assertFalse(reply.get('script_proof'))
            self.assertEqual(reply.get('script_skip'), 'time-macro')
        _, reply = self.compile(enabled=False)
        self.assertFalse(reply.get('script_proof'))


if __name__ == '__main__':
    unittest.main()
