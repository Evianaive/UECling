"""Module discovery without requiring a UE installation."""
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import build_plan
from GenerateHeaderModules import generate
from ResolveUeModules import (ModuleIndex, check_ufunction_layout, native_probe_headers, plain_prefix,
                              scan_args, scan_identity, unresolved_names)


class ModuleTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.target = dict(Platform="Win64", Configuration="Development", Name="SampleEditor",
                           Modules={}, Binaries=[])
        self.uht = dict(TargetName="SampleEditor", Modules=[])

    def test_live_coding_macro_must_match_coreuobject_layout(self):
        dll = self.root / "Binaries/Win64/UnrealEditor-CoreUObject.dll"
        self.target["Binaries"] = [dict(Type="DynamicLinkLibrary", File=str(dll), Modules=["CoreUObject"])]
        index = ModuleIndex(self.target, self.uht)
        header = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/CoreUObject/Definitions.h"
        header.parent.mkdir(parents=True)
        off = dict(id="Off", arguments=["-DWITH_LIVE_CODING=0"])
        on = dict(id="On", arguments=["/D", "WITH_LIVE_CODING=1"])
        check_ufunction_layout(index, [off, on])  # no evidence from the engine
        header.write_text("#define WITH_LIVE_CODING 1\n", encoding="utf-8-sig")
        check_ufunction_layout(index, [on, dict(id="Standalone")])
        with self.assertRaisesRegex(ValueError, "UFunction layout mismatch for Off"):
            check_ufunction_layout(index, [on, off])
        header.write_text("#define WITH_LIVE_CODING 0\n")
        check_ufunction_layout(index, [off])
        with self.assertRaisesRegex(ValueError, "UFunction layout mismatch for On"):
            check_ufunction_layout(index, [on])

    def test_registration_scan_needs_exact_generated_source(self):
        directory = self.root / "registration"
        directory.mkdir()
        source = directory / "Widget.generated.cpp"
        source.write_text('#include "A.h"\n#define GENERATED 1\n#include "B.h"\n')
        self.assertIsNone(scan_identity(source, None))
        self.assertIsNone(scan_identity(source, self.root))
        first = scan_identity(source, directory)
        self.assertTrue(first.startswith("registration:"))
        source.write_text(source.read_text().replace("B.h", "C.h"))
        self.assertNotEqual(first, scan_identity(source, directory))
        self.assertEqual(unresolved_names((str(source), "A.h", "Z.h", "A.h")), ("A.h", "Z.h"))

    def module(self, name):
        folder = self.root / "Source" / name
        public = folder / "Public"
        public.mkdir(parents=True)
        self.target["Modules"][name] = dict(Type="CPlusPlus", Directory=str(folder),
            PublicIncludePaths=[str(public)], PublicDependencyModules=[], PublicDefinitions=[])
        return public

    def index(self):
        return ModuleIndex(self.target, self.uht)

    def test_non_reflected_ambiguous_and_private(self):
        a = self.module("Alpha")
        (a / "Plain.h").touch()
        (a.parent / "Private").mkdir()
        (a.parent / "Private" / "Hidden.h").touch()
        match = self.index().owner("Plain.h")
        self.assertEqual(match["module"], "Alpha")
        self.assertFalse(match["uht"])
        (self.module("Beta") / "Plain.h").touch()
        with self.assertRaisesRegex(ValueError, "Ambiguous UE include.*Alpha.*Beta"):
            self.index().owner("Plain.h")
        with self.assertRaisesRegex(ValueError, "No UE public header"):
            self.index().owner("Hidden.h")
        with self.assertRaisesRegex(ValueError, "non-module"):
            self.index().owner("../Private/Hidden.h")

    def test_public_paths_and_cycle(self):
        a, b, c, d = map(self.module, ("Alpha", "Beta", "OnlyHeaders", "Unused"))
        generated = self.root / "Gen"
        generated.mkdir()
        (a / "Widget.h").touch()
        self.uht["Modules"].append(dict(Name="Alpha", BaseDirectory=str(a.parent),
            OutputDirectory=str(generated), PublicHeaders=[str(a / "Widget.h")]))
        mods = self.target["Modules"]
        mods["Alpha"].update(PublicDependencyModules=["Beta"], PublicDefinitions=["EXISTING=1"])
        mods["Beta"].update(PublicDependencyModules=["Alpha"], PublicIncludePathModules=["OnlyHeaders"])
        mods["OnlyHeaders"].update(PublicDependencyModules=["Unused"], PublicIncludePathModules=["Beta"])
        index = self.index()
        self.assertTrue(index.owner("Widget.h")["uht"])
        obj = dict(arguments=["-DEXISTING=0"])
        index.expand(obj, ["Alpha"])
        self.assertEqual(obj["include_dirs"], list(map(str, [a, generated, b, c])))
        self.assertIn("-DBETA_API=DLLIMPORT", obj["arguments"])
        self.assertNotIn("-DONLYHEADERS_API=DLLIMPORT", obj["arguments"])
        self.assertNotIn("-DEXISTING=1", obj["arguments"])

    def test_reflection_probe_keeps_shared_uobject_entry_order(self):
        def match(module, include):
            return dict(module=module, include=include, header=str(self.root / module / include))

        obj = match("CoreUObject", "UObject/Object.h")
        macros = match("CoreUObject", "UObject/ObjectMacros.h")
        package = match("CoreUObject", "UObject/Package.h")
        widget = match("UMG", "Blueprint/UserWidget.h")
        owner = dict(matches=[obj, macros, match("CoreUObject", "UObject/Other.h"), widget])
        plain = dict(modules=["CoreUObject", "UMG"], matches=[package, widget])
        cross = dict(plain, matches=[obj, macros, *plain["matches"]])
        expected = [Path(m["header"]) for m in cross["matches"]]
        self.assertEqual(native_probe_headers(plain, owner), expected)
        self.assertEqual(native_probe_headers(cross, owner), expected)
        self.assertEqual(native_probe_headers(plain), expected[2:])
        ui = dict(modules=["UMG"], matches=[widget])
        self.assertEqual(native_probe_headers(ui, owner), [Path(widget["header"])])
        self.assertEqual(plain["matches"], [package, widget])

    def test_binary_and_target_checks(self):
        self.module("Alpha")
        self.uht["TargetName"] = "OtherEditor"
        with self.assertRaisesRegex(ValueError, "same Editor"):
            self.index()
        self.uht["TargetName"] = "SampleEditor"
        dll = self.root / "Binaries/Win64/UnrealEditor-Alpha.dll"
        dll.parent.mkdir(parents=True)
        self.target["Binaries"].append(dict(Type="DynamicLinkLibrary", File=str(dll), Modules=["Alpha"]))
        with self.assertRaisesRegex(ValueError, "module DLL"):
            self.index().library("Alpha")
        dll.touch()
        with self.assertRaisesRegex(ValueError, "import library"):
            self.index().library("Alpha")
        lib = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/Alpha/UnrealEditor-Alpha.lib"
        lib.parent.mkdir(parents=True)
        lib.touch()
        self.assertEqual(self.index().library("Alpha"), str(lib))

    def test_scan_only_removes_incremental_parser_switch(self):
        args = ["-DVALUE=1", "-Xclang", "-fincremental-extensions", "-Xclang", "-fno-spell-checking"]
        result = scan_args(dict(arguments=args), Path)
        self.assertEqual(result[-3:], ["-DVALUE=1", "-Xclang", "-fno-spell-checking"])
        self.assertNotIn("-fincremental-extensions", result)
        self.assertIn("-fincremental-extensions", args)

    def test_observed_public_path_through_intermediate_module(self):
        top, bridge, base, hidden = map(self.module, ("Widget", "Bridge", "Base", "Hidden"))
        self.target["Modules"]["Widget"].update(PublicDependencyModules=["Bridge"],
                                                PrivateDependencyModules=["Base", "Hidden"])
        self.target["Modules"]["Bridge"]["PublicDependencyModules"] = ["Base"]
        for path in (top, base, hidden):
            (path / "Entry.h").write_text("#pragma once\n")
        trace = self.root / "includes.log"
        trace.write_text(f". {top / 'Entry.h'}\n.. {base / 'Entry.h'}\n.. {hidden / 'Entry.h'}\n")
        index = self.index()
        self.assertEqual([m["module"] for m in index.visible_entries(trace)], ["Widget"])
        selected = index.pcm_candidates(trace)
        self.assertEqual(selected, ["Base", "Widget"])
        mapping, report = generate(self.target, selected, [trace], transitive=True)
        self.assertIn("use UEBase", mapping)
        self.assertNotIn("Hidden", mapping)
        self.assertEqual(report["entries"]["Base"][(base / "Entry.h").as_posix()], ["Widget"])
        self.assertEqual(self.target["Modules"]["Widget"]["PublicDependencyModules"], ["Bridge"])

    def test_discovery_cache_rejects_nontrivial_preprocessor_inputs(self):
        src = self.root / "test.cpp"
        single = '#include "Blueprint/UserWidget.h"\n'
        src.write_bytes((single + 'int f() { return 42; }\n').encode())
        self.assertEqual(plain_prefix(src), single)
        for case in ['#include HEADER\n', '#if 0\n' + single + '#endif\n',
                     single + 'int x;\n#include "Other.h"\n', single + '%:include "Other.h"\n',
                     single + '??=include "Other.h"\n', single + '#define LOCAL 1\n',
                     single + '??/\n%:include "Other.h"\n',
                     single + '\\\n#include "Other.h"\n']:
            src.write_bytes(case.encode())
            self.assertIsNone(plain_prefix(src), case)

    def test_plain_function_expressions_reuse_include_scan(self):
        src = self.root / "test.cpp"
        prefix = '\r\n#include "Types.h"\r\n \r\n#include "Blueprint/UserWidget.h"\r\n'
        for body in ('int f() { return ok() ? 1 : -1; }', 'int f(int n) { return n % 7; }',
                     'void f() { printf("%d", 42); }'):
            src.write_bytes((prefix + body).encode("utf-8-sig"))
            self.assertEqual(plain_prefix(src), prefix)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_auto_pcm_discovery_and_edit(self):
        top, base = map(self.module, ("Widget", "Base"))
        self.target["Modules"]["Widget"]["PublicDependencyModules"] = ["Base"]
        dll = self.root / "Binaries/Win64/UnrealEditor-Widget.dll"
        lib = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/Widget/UnrealEditor-Widget.lib"
        for path in (dll, lib):
            path.parent.mkdir(parents=True)
            path.touch()  # Only compile an OBJ. No mock binary is linked or loaded.
        self.target["Binaries"].append(dict(Type="DynamicLinkLibrary", File=str(dll), Modules=["Widget"]))
        (self.root / "target.json").write_text(json.dumps(self.target))
        (self.root / "uht.json").write_text(json.dumps(self.uht))
        (top / "Widget.h").write_text('#pragma once\n#include "Base.h"\n')
        leaf = base / "Base.h"
        leaf.write_text("#pragma once\nconstexpr int N=1;\n")
        scripts = self.root / "Scripts"
        scripts.mkdir()
        src = scripts / "Lookup.cpp"
        prefix = '#include "Widget.h"\n'
        node = dict(id="Lookup", source="Lookup.cpp", arguments=["-std=c++20"])
        cfg = dict(ubt="../target.json", uht="../uht.json", header_modules=True)
        plan = self.root / "plan.json"
        data = dict(version=1, directory="Scripts", cache="../cache",
                    worker=os.environ["UECLING_TEST_WORKER"], objects=[node], win64_ue_modules=cfg)

        def run():
            plan.write_text(json.dumps(data))
            log = []
            result = build_plan(plan, None, None, log.append)
            self.assertEqual(json.loads(plan.read_text()), data)
            return result["ue_modules"]["Lookup"], log

        for visible in (False, True):
            node["include_dirs"] = [str(top), str(base)] if visible else []
            src.write_text(prefix + 'int f(){return N;}\n')
            found, log = run()
            self.assertEqual(found["modules"], ["Widget"])
            self.assertEqual(found["libraries"], [str(lib)])
            self.assertEqual(found["pcm_candidates"], ["Base", "Widget"])
            self.assertIn("built include-scan-Lookup", log)
            src.write_text(prefix + 'int f(){return N+1;}\n')
            again, log = run()
            self.assertEqual(again, found)
            self.assertIn("reused include-scan-Lookup", log)
            self.assertTrue(any(line.startswith("reused native-map-") for line in log))
            self.assertIn("built obj-Lookup", log)

        def module_files():
            return {p: (p.stat().st_ino, p.stat().st_mtime_ns) for p in (self.root / "cache/pcm").rglob("*.pcm")}

        initial = module_files()
        self.assertTrue(initial)
        (scripts / "NewHelper.h").write_text("#pragma once\nconstexpr int Extra = 3;\n")
        src.write_text(prefix + '#include "NewHelper.h"\nint f(){return N+Extra;}\n')
        _, log = run()
        self.assertIn("built include-scan-Lookup", log)
        self.assertIn("built obj-Lookup", log)
        self.assertTrue(any(line.startswith("reused native-map-") for line in log))
        self.assertEqual(module_files(), initial)

        before = leaf.stat()
        leaf.write_text("#pragma once\nconstexpr int N=2;\n")
        os.utime(leaf, ns=(before.st_atime_ns, before.st_mtime_ns))
        _, log = run()
        self.assertNotEqual(module_files(), initial)
        self.assertIn("built include-scan-Lookup", log)
        self.assertTrue(any(line.startswith("built native-map-") for line in log))
        self.assertIn("built obj-Lookup", log)
        (scripts / "Widget.h").write_text("#pragma once\nconstexpr int N=3;\n")
        found, log = run()
        self.assertEqual(found["modules"], [])
        self.assertNotIn("header_module_map", found)
        self.assertIn("built include-scan-Lookup", log)
        src.write_text('#if 0\n#include "Absent.h"\n#endif\nint f(){return 5;}\n')
        found, log = run()
        self.assertEqual(found["modules"], [])
        self.assertFalse(any("include-scan-" in line for line in log))
