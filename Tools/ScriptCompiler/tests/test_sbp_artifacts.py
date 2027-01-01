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
        return json.loads(self.memory[OFFSET + CAPACITY:OFFSET + CAPACITY + length])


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

    def test_partial_capture_rechecks_previous_binary_proof(self):
        from unittest.mock import patch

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
        from unittest.mock import patch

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
