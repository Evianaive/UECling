"""Check the Win64 UE allocation contract independently of an installed Editor."""
import ctypes
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from Win64Allocation import BINARY, MODULE, operator_names, prepare_allocation_library
from BuildIncremental import write_response


class Win64AllocationTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.library = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development" / MODULE / (BINARY + ".lib")
        self.library.parent.mkdir(parents=True)
        self.build = SimpleNamespace(
            allocation_plugin=self.root, path=lambda p: (self.root / p).resolve(),
            binary_paths=set(), file_hash=lambda p: hashlib.sha256(p.read_bytes()).hexdigest(),
            report=lambda _: None)
        self.names = operator_names()

    def archive(self, names):
        # This is only the content queried by the preflight, not a linkable .lib.
        self.library.write_bytes(b"!<arch>\n" + (BINARY + ".dll").encode() + b"\0" +
                                 b"".join(b"__imp_" + name + b"\0" for name in names))

    def test_ue_overload_families(self):
        self.assertEqual(24, len(set(self.names)))
        for op, count in ((b"??2@", 4), (b"??_U@", 4), (b"??3@", 8), (b"??_V@", 8)):
            self.assertEqual(count, sum(s.startswith(op) for s in self.names))

    def test_every_link_has_exactly_one_provider_before_crt(self):
        self.archive(self.names)
        relative = str(self.library.relative_to(self.root))
        other = self.root / "other" / self.library.name.upper()
        plan = [dict(libraries=["msvcrt.lib", relative, "ucrt.lib", str(self.library), str(other)]), {}]
        for _ in range(2):
            prepare_allocation_library(self.build, plan)
        self.assertEqual(plan[0]["libraries"], [str(self.library), "msvcrt.lib", "ucrt.lib"])
        self.assertEqual(plan[1]["libraries"], [str(self.library)])
        self.assertIn(self.library, self.build.binary_paths)
        self.assertEqual(self.library, self.build.allocation_provider)

    def test_ubt_lookup_and_standalone(self):
        del self.build.allocation_plugin
        self.archive(self.names)
        plan = [dict(libraries=["msvcrt.lib"])]
        prepare_allocation_library(self.build, plan)
        self.assertEqual(plan[0]["libraries"], ["msvcrt.lib"])
        index = SimpleNamespace(modules={MODULE: {}}, library=lambda name: self.library if name == MODULE else None)
        prepare_allocation_library(self.build, plan, index)
        self.assertEqual(plan[0]["libraries"], [str(self.library), "msvcrt.lib"])

    def test_missing_or_incomplete_provider_does_not_fall_back(self):
        plan = [dict(libraries=["msvcrt.lib"])]
        with self.assertRaisesRegex(ValueError, "Missing UE allocation library"):
            prepare_allocation_library(self.build, plan)
        self.library.write_bytes(b"not an import library")
        with self.assertRaisesRegex(ValueError, "Invalid Win64"):
            prepare_allocation_library(self.build, plan)
        self.archive(self.names[:5])
        with self.assertRaisesRegex(ValueError, "Missing UE allocation operator"):
            prepare_allocation_library(self.build, plan)
        self.assertEqual(plan[0]["libraries"], ["msvcrt.lib"])

    def test_dll_local_crt_symbols_never_come_from_the_allocation_archive(self):
        for leaked in (b"_tls_index", b"__tlregdtor", b"_Init_thread_abort", b"_Init_thread_epoch",
                       b"_Init_thread_footer", b"_Init_thread_header"):
            self.archive((*self.names, leaked))
            plan = [dict(libraries=["msvcrt.lib"])]
            with self.assertRaisesRegex(ValueError, "DLL-local CRT symbol " + leaked.decode()):
                prepare_allocation_library(self.build, plan)
            self.assertEqual(plan[0]["libraries"], ["msvcrt.lib"])
        self.archive((*self.names, b"_tls_index_suffix"))
        prepare_allocation_library(self.build, [{}])

    def test_changed_library_and_prefix_collision_are_revalidated(self):
        self.archive(self.names)
        first_digest = self.build.file_hash(self.library)
        prepare_allocation_library(self.build, [{}])
        name = self.names[-1]
        self.library.write_bytes(self.library.read_bytes().replace(name + b"\0", name + b"X"))
        with self.assertRaisesRegex(ValueError, "Missing UE allocation operator"):
            prepare_allocation_library(self.build, [{}])
        self.build.file_hash = lambda p: first_digest
        with self.assertRaisesRegex(ValueError, "changed while reading"):
            prepare_allocation_library(self.build, [{}])


@unittest.skipUnless(os.name == "nt" and os.getenv("UECLING_TEST_WORKER") and os.getenv("UECLING_TEST_MEMORY_LINK"),
                     "Set UECLING_TEST_WORKER and UECLING_TEST_MEMORY_LINK to run native Win64 checks")
class NativeNotebookAllocationTests(unittest.TestCase):
    def compile(self, code, initializer=""):
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            source = folder / "test.cpp"
            obj = folder / "test.obj"
            rsp = folder / "compile.rsp"
            source.write_text(code + '\nextern "C" void UEClingNotebookInitialize() {' + initializer + '}\n',
                              encoding="utf-8")
            write_response(rsp, ["clang", "--no-default-config", "-nostdinc", "--target=x86_64-pc-windows-msvc",
                                 "-std=c++20", "-c", "-o", obj.as_posix(), source.as_posix()])
            subprocess.run([os.environ["UECLING_TEST_WORKER"], "--compile-only", rsp], check=True)
            return obj.read_bytes()

    def link(self, version, data, evaluate=False):
        dll = ctypes.CDLL(os.environ["UECLING_TEST_MEMORY_LINK"])
        fn = getattr(dll, "UEClingLinkObjectV" + str(version))
        pointer = ctypes.c_void_p
        ref = ctypes.POINTER(pointer)
        uint = ctypes.c_uint
        fn.argtypes = [ref, uint, pointer, uint, ctypes.c_char_p, ctypes.c_int, ref, ref, pointer, uint]
        fn.restype = ctypes.c_int
        handle, init, value = pointer(), pointer(), pointer()
        error = ctypes.create_string_buffer(2048)
        ok = fn(ctypes.byref(handle), 1, data, len(data), hashlib.sha256(data).hexdigest().encode(), int(evaluate),
                ctypes.byref(init), ctypes.byref(value), error, len(error))
        self.assertEqual(bool(ok), bool(handle.value))
        self.assertEqual(bool(ok), bool(init.value))
        if evaluate:
            self.assertTrue(ok, error.value.decode())
            self.assertTrue(value.value)
            find = dll.UEClingFindObjectExportV1
            find.argtypes = [pointer, ctypes.c_char_p]
            find.restype = pointer
            storage = find(handle, b"CellData")
            self.assertTrue(storage)
            # A tiny cell needs just a few pages. Separate Windows reservations
            # would put the sections at least one allocation granule apart.
            self.assertLess(abs(storage - init.value), 32 * 1024)
            ctypes.CFUNCTYPE(None)(init.value)()
            self.assertEqual(ctypes.CFUNCTYPE(ctypes.c_longlong)(value.value)(), 42)
        return bool(ok), error.value.decode()

    def test_cell_initializer_and_writable_data_share_a_reservation(self):
        dll = ctypes.CDLL(os.environ["UECLING_TEST_MEMORY_LINK"])
        self.assertGreaterEqual(dll.UEClingMemoryLinkVersion(), 3)
        obj = self.compile('extern "C" { int CellData[3]; }\n'
                           'extern "C" long long UEClingNotebookValue1() { return CellData[1]; }',
                           "CellData[1] = 42;")
        self.assertEqual(self.link(1, obj, evaluate=True), (True, ""))

    def test_standalone_is_available_and_editor_requires_ue(self):
        obj = self.compile("")
        self.assertEqual(self.link(1, obj), (True, ""))
        ok, error = self.link(2, obj)
        self.assertFalse(ok)
        self.assertIn("Missing UE allocation operator", error)

    def test_notebook_thread_local_requires_dll(self):
        obj = self.compile("thread_local int Value = 59; int Read() { return Value; }")
        ok, error = self.link(2, obj)
        self.assertFalse(ok)
        self.assertIn("TLS require the normal DLL linker", error)

    def test_cell_cannot_shadow_one_global_replacement(self):
        obj = self.compile("void* operator new(__SIZE_TYPE__) { static char storage[64]; return storage; }")
        ok, error = self.link(2, obj)
        self.assertFalse(ok)
        self.assertIn("cannot replace a UE global allocation operator", error)


if __name__ == "__main__":
    unittest.main()
