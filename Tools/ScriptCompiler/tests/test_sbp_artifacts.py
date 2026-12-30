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
    def open(self, directory, worker, mode="--notebook-shared-interpreter"):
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
