"""Win64 import ABI and PCM ownership. UECLING_TEST_WORKER enables real COFF checks."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import build_plan, digest, write_response
from GenerateHeaderModules import MSVC_WINDOWS, generate, import_library_path, uses_win32_imports


class Win64ApiTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        dll = self.root / "Binaries/Win64/UnrealEditor-Core.dll"
        dll.parent.mkdir(parents=True)
        dll.touch()
        self.lib = import_library_path(dll, "Core")
        self.lib.parent.mkdir(parents=True)
        self.archive = b"!<arch>\n__IMPORT_DESCRIPTOR_UnrealEditor-Core\x00"
        self.wrapper = b"__imp_?GetCurrentThreadId@Windows@@YAKXZ\x00"
        self.lib.write_bytes(self.archive + bytes(len(self.wrapper)))
        public = self.root / "Core/Public"
        self.header = public / "Microsoft/MinimalWindowsApi.h"
        self.redirect = public / "Windows/MinimalWindowsApi.h"
        self.entry = public / "CoreMinimal.h"
        for path in (self.header, self.redirect):
            path.parent.mkdir(parents=True)
        (public / "CoreTypes.h").write_text(
            '#pragma once\n#ifndef __clang__\n#error Missing Clang in CoreTypes\n#endif\n')
        self.header.write_text(
            '#pragma once\n#include "CoreTypes.h"\nnamespace Windows {\n'
            '#ifdef __clang__\n#define API __declspec(dllimport)\n'
            '#else\n#define API extern "C" __declspec(dllimport)\n#endif\n'
            'API unsigned long __stdcall GetCurrentThreadId();\n'
            'API void* __stdcall TlsGetValue(unsigned long);\n}\n')
        self.redirect.write_text('#pragma once\n#include "Microsoft/MinimalWindowsApi.h"\n')
        self.entry.write_text('#pragma once\n#include "Windows/MinimalWindowsApi.h"\n'
                              '#ifndef __clang__\n#error Missing Clang after include\n#endif\n')
        self.trace = self.root / "includes.log"
        self.trace.write_text(f". {self.entry}\n.. {self.redirect}\n... {self.header}\n. {self.header}\n",
                              encoding="utf-8")
        self.target = dict(Name="ExampleEditor", Platform="Win64", Configuration="Development",
                           Binaries=[dict(Type="DynamicLinkLibrary", Modules=["Core"], File=str(dll))],
                           Modules=dict(Core=dict(Type="CPlusPlus", Directory=str(public.parent),
                                                  PublicIncludePaths=[str(public)], PublicDependencyModules=[],
                                                  PublicDefinitions=[])))

    def test_compatible_external_driver_uses_installed_preamble_without_shadowing(self):
        from GenerateHeaderModules import windows_preamble
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            private = root / "checkout" / MSVC_WINDOWS.name
            private.parent.mkdir()
            private.write_bytes(MSVC_WINDOWS.read_bytes())
            installed = root / "Plugins/UECling/Tools/ScriptCompiler/Preambles" / private.name
            self.assertEqual(windows_preamble(root, private), private)
            installed.parent.mkdir(parents=True)
            installed.write_bytes(private.read_bytes())
            self.assertEqual(windows_preamble(root, private), installed)
            mapping, _ = generate(self.target, ["Core"], [self.trace], win32_imports=True, preamble=installed)
            self.assertIn(installed.as_posix(), mapping)
            self.assertNotIn(private.as_posix(), mapping)
            installed.write_bytes(private.read_bytes() + b"// changed\n")
            self.assertEqual(windows_preamble(root, private), private)
            installed.write_bytes(private.read_bytes())
            for path in (installed, private):
                shadow = path.parent / "CoreTypes.h"
                shadow.touch()
                self.assertEqual(windows_preamble(root, private), private)
                shadow.unlink()

    def test_core_library_content_selects_the_abi(self):
        build = SimpleNamespace(binary_paths=set(), file_hash=digest)
        original = self.lib.stat()
        self.assertTrue(uses_win32_imports(self.target, build))
        self.assertIn(self.lib, build.binary_paths)
        mapping, _ = generate(self.target, ["Core"], [self.trace])
        self.assertLess(mapping.index(MSVC_WINDOWS.as_posix()), mapping.index(self.entry.as_posix()))
        for header in (self.header, self.redirect):
            self.assertEqual(mapping.count(header.as_posix()), 1)
        self.lib.write_bytes(self.archive + self.wrapper)
        os.utime(self.lib, ns=(original.st_atime_ns, original.st_mtime_ns))
        self.assertFalse(uses_win32_imports(self.target, build))
        self.assertNotIn(MSVC_WINDOWS.as_posix(), generate(self.target, ["Core"], [self.trace])[0])
        self.lib.write_bytes(b"not an import archive")
        self.assertFalse(uses_win32_imports(self.target, build))
        self.lib.unlink()
        self.assertFalse(uses_win32_imports(self.target, build))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER on Win64")
    def test_deep_core_include_and_switching_target_abi(self):
        public = self.root / "Widget/Public"
        public.mkdir(parents=True)
        (public / "Widget.h").write_text('#pragma once\n#include "Detail.h"\n')
        (public / "Detail.h").write_text('#pragma once\n#include "CoreMinimal.h"\n')
        dll = self.root / "Binaries/Win64/UnrealEditor-Widget.dll"
        dll.touch()
        lib = import_library_path(dll, "Widget")
        lib.parent.mkdir()
        lib.touch()
        self.target["Binaries"].append(dict(Type="DynamicLinkLibrary", Modules=["Widget"], File=str(dll)))
        self.target["Modules"]["Widget"] = dict(Type="CPlusPlus", Directory=str(public.parent),
                                                PublicIncludePaths=[str(public)], PublicDefinitions=[],
                                                PublicDependencyModules=["Core"])
        (self.root / "target.json").write_text(json.dumps(self.target))
        (self.root / "uht.json").write_text(json.dumps(dict(TargetName=self.target["Name"], Modules=[])))
        scripts = self.root / "Scripts"
        scripts.mkdir()
        (scripts / "Read.cpp").write_text('#include "Widget.h"\n'
                                         'unsigned long Read(){return Windows::GetCurrentThreadId();}\n')
        plan = self.root / "plan.json"
        cfg = dict(ubt="../target.json", uht="../uht.json")
        data = dict(version=1, directory="Scripts", cache="../cache", worker=os.environ["UECLING_TEST_WORKER"],
                    objects=[dict(id="Read", source="Read.cpp", arguments=["-std=c++20", "-fms-extensions"])],
                    win64_ue_modules=cfg)
        for modules in (False, True):
            cfg["header_modules"] = modules
            plan.write_text(json.dumps(data))
            for use_core in (False, True, False):
                self.lib.write_bytes(self.archive + (self.wrapper if use_core else bytes(len(self.wrapper))))
                result = build_plan(plan, None, None, lambda msg: None)
                report = result["ue_modules"]["Read"]
                self.assertEqual(report["modules"], ["Widget"])
                if modules and not use_core:
                    self.assertEqual(report["windows_api"], "win32")
                    self.assertIn("Core", report["pcm_candidates"])
                contents = Path(result["objects"]["Read"]).read_bytes()
                self.assertEqual(b"__imp_GetCurrentThreadId\x00" in contents, not use_core)
                self.assertEqual(b"__imp_?GetCurrentThreadId@Windows@@" in contents, use_core)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER on Win64")
    def test_real_pcm_preserves_compiler_and_import_names(self):
        for use_core in (False, True):
            if use_core:
                self.lib.write_bytes(self.archive + self.wrapper)
            out = self.root / ("native" if use_core else "win32")
            out.mkdir()
            mapping, _ = generate(self.target, ["Core"], [self.trace])
            module_map = out / "module.modulemap"
            module_map.write_text(mapping, encoding="utf-8")
            initial = None
            for direct_first in (False, True):
                names = ["CoreMinimal.h", "Microsoft/MinimalWindowsApi.h", "Windows/MinimalWindowsApi.h"]
                if direct_first:
                    names.reverse()
                source = out / "check.cpp"
                source.write_text("".join(f'#include "{n}"\n' for n in names) +
                                  '#ifndef __clang__\n#error Clang not restored\n#endif\n'
                                  'void* Read() { return Windows::TlsGetValue(Windows::GetCurrentThreadId()); }\n')
                obj, rsp = out / "check.obj", out / "compile.rsp"
                write_response(rsp, ["clang", "--no-default-config", "-nostdinc", "-std=c++20",
                                     "-fms-extensions", "-fmodules", "-fcxx-modules", "-fno-implicit-module-maps",
                                     "-fmodule-map-file=" + module_map.as_posix(),
                                     "-fmodules-cache-path=" + (out / "pcm").as_posix(),
                                     "-I", self.entry.parent.as_posix(), "-c", "-o", obj.as_posix(), source.as_posix()])
                subprocess.run([os.environ["UECLING_TEST_WORKER"], "--compile-only", rsp], cwd=out, check=True)
                contents = obj.read_bytes()
                for name in (b"GetCurrentThreadId", b"TlsGetValue"):
                    self.assertEqual(b"__imp_" + name + b"\x00" in contents, not use_core)
                    self.assertEqual(b"__imp_?" + name + b"@Windows@@" in contents, use_core)
                pcm, = (out / "pcm").rglob("*.pcm")
                stamp = pcm, pcm.stat().st_mtime_ns
                if initial:
                    self.assertEqual(stamp, initial)
                initial = stamp
