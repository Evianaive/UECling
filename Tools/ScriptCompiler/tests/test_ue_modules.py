"""Module discovery without requiring a UE installation."""
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from AuditUeImports import probe
from BuildIncremental import Build, build_plan, digest, locked_cache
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

    def test_generated_map_is_stable_and_repairs_a_damaged_file(self):
        plan = dict(version=1, cache="cache", worker="unused.exe")
        build = Build(self.root / "plan.json", plan, None, self.fail)
        first, second = self.root / "first", self.root / "second"
        first.mkdir()
        second.mkdir()
        text = 'module Example { header "D:/Public/Example.h" }\n'
        with locked_cache(build.cache):
            path = build.publish_generated_map(first, text)
            expected = digest(path)
            stamp = path.stat()
            self.assertEqual(build.publish_generated_map(second, text), path)
            self.assertEqual(path.stat().st_ino, stamp.st_ino)
            self.assertEqual(path.stat().st_mtime_ns, stamp.st_mtime_ns)
            changed = build.publish_generated_map(second, text.replace("Example.h", "Other.h"))
            self.assertNotEqual(path, changed)
            self.assertEqual(digest(path), expected)

            path.write_bytes(b"truncated")
            retry = Build(self.root / "plan.json", plan, None, self.fail)
            self.assertNotEqual(retry.file_hash(path), expected)
            self.assertEqual(retry.publish_generated_map(first, text), path)
            self.assertEqual(retry.file_hash(path), expected)
            self.assertEqual(digest(path), expected)

    def test_audit_imports_checks_provider_and_names_without_loading_the_dll(self):
        self.module("Sample")
        path = self.root / "Binaries/Win64/UnrealEditor-Sample.dll"
        library = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/Sample/UnrealEditor-Sample.lib"
        for p in (path, library):
            p.parent.mkdir(parents=True)
            p.touch()
        self.target["Binaries"] = [dict(Type="DynamicLinkLibrary", File=str(path), Modules=["Sample"])]
        index = self.index()
        self.assertEqual(probe(index, "Missing", self.root, "worker", self.root)["status"], "no_target_dll")
        dll = index.binaries["Sample"].name
        nm = "__imp_?Do@FPlain@@QEAAXXZ\n__imp_Data\nother\n"
        member = b"\0\0\0\1\0\0\0\0__imp_?Do@FPlain@@QEAAXXZ\0"
        library.write_bytes(b"!<arch>\n" + b"/".ljust(48) + str(len(member)).encode().ljust(10) + b"\x60\n" + member)
        exports = "  Name: ?Do@FPlain@@QEAAXXZ\n  Name: Data\n  Name: \n  RVA: 125\n  Name: Extra\n"
        imports = f"  Name: {dll}\n  Symbol: ?Do@FPlain@@QEAAXXZ (4)\n  Symbol: Data (5)\n"

        def run(provided, linked):
            with patch("AuditUeImports.invoke", side_effect=[nm, provided, "", linked]) as tool:
                result = probe(index, "Sample", self.root, "worker", self.root)
                self.assertEqual(tool.call_args_list[2].args[:2], ("worker", "--link"))
                return result

        result = run(exports, imports)
        self.assertEqual(result["status"], "verified")
        self.assertEqual(result["imported"], 2)
        self.assertEqual(result["cpp_imports"], 1)
        self.assertEqual(result["dll_only"], ["Extra"])
        self.assertEqual(run(exports, imports.replace(dll, "Other.dll"))["status"], "failed")
        self.assertEqual(run(exports.replace("Data", "Changed"), imports)["missing_exports"], ["Data"])
        self.assertEqual(run(exports, imports.replace("Data", "Changed"))["missing_imports"], ["Data"])
        library.write_bytes(b"missing symbol table")
        self.assertEqual(run(exports, imports)["missing_cpp"], ["?Do@FPlain@@QEAAXXZ"])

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

    def test_ubt_short_name_stays_in_the_matching_target(self):
        name = "MaterialShaderQualitySettings"
        dll = self.root / "Binaries/Win64" / f"UnrealEditor-{name}.dll"
        dll.parent.mkdir(parents=True)
        dll.touch()
        self.target["Binaries"] = [dict(Type="DynamicLinkLibrary", File=str(dll), Modules=[name])]
        index = self.index()
        root = self.root / "Intermediate/Build/Win64/x64/UnrealEditor"
        lib = root / "Development/MSQS" / dll.with_suffix(".lib").name
        lib.parent.mkdir(parents=True)
        other = root / "DebugGame/MSQS" / lib.name
        other.parent.mkdir(parents=True)
        other.write_bytes(b"!<arch>\n" + dll.name.encode() + b"\0")
        with self.assertRaisesRegex(ValueError, "No matching import library"):
            index.library(name)
        lib.write_bytes(b"!<arch>\nUnrealEditor-Unrelated.dll\0")
        with self.assertRaisesRegex(ValueError, "does not identify"):
            index.library(name)
        lib.write_bytes(other.read_bytes())
        self.assertEqual(index.library(name), str(lib))
        stale = lib.parent.parent / "Obsolete" / lib.name
        stale.parent.mkdir()
        stale.write_bytes(lib.read_bytes())
        with self.assertRaisesRegex(ValueError, "Ambiguous import library"):
            index.library(name)
        normal = lib.parent.parent / name / lib.name
        normal.parent.mkdir()
        normal.touch()
        self.assertEqual(index.library(name), str(normal))

    def test_ubt_binary_subfolder_and_short_name(self):
        name = "AndroidDeviceDetection"
        dll = self.root / "Plugin/Binaries/Win64/Android" / f"UnrealEditor-{name}.dll"
        dll.parent.mkdir(parents=True)
        dll.touch()
        self.target["Binaries"] = [dict(Type="DynamicLinkLibrary", File=str(dll), Modules=[name])]
        index = self.index()
        dev = self.root / "Plugin/Intermediate/Build/Win64/x64/UnrealEditor/Development"
        wrong = dev / name / dll.with_suffix(".lib").name
        wrong.parent.mkdir(parents=True)
        wrong.touch()
        with self.assertRaisesRegex(ValueError, "No matching import library"):
            index.library(name)
        lib = dev / "Android/ADD" / wrong.name
        lib.parent.mkdir(parents=True)
        lib.write_bytes(b"!<arch>\n" + dll.name.encode() + b"\0")
        self.assertEqual(index.library(name), str(lib))
        index.binaries[name] = dll.parent.parent / ".." / "Win64/Android" / dll.name
        with self.assertRaisesRegex(ValueError, "Unexpected Win64 module DLL"):
            index.library(name)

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

    def test_global_engine_source_root_does_not_become_a_module(self):
        source = self.root / "Engine/Source"
        core = source / "Runtime/Core"
        public = core / "Public"
        public.mkdir(parents=True)
        self.target["Modules"]["Core"] = dict(Type="CPlusPlus", Directory=str(core),
            PublicIncludePaths=[str(public)], PublicDependencyModules=[], PublicDefinitions=[])
        index = self.index()
        obj = dict(include_dirs=[str(public)])
        index.add_engine_source(obj)
        index.add_engine_source(obj)
        self.assertEqual(obj["include_dirs"], [str(public), str(source)])
        self.assertNotIn(source, index.roots)
        self.assertIsNone(index.native_header(source / "Runtime/Core/Internal/Helper.h"))
        self.target["Modules"]["Core"]["Directory"] = str(self.root / "Source/Core")
        untouched = {}
        self.index().add_engine_source(untouched)
        self.assertEqual(untouched, {})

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
        mods["OnlyHeaders"].update(PublicDependencyModules=["Unused"], PublicIncludePathModules=["Beta"],
                                   PublicDefinitions=["VISIBLE_THROUGH_HEADER=1", "EXISTING=2"])
        index = self.index()
        self.assertTrue(index.owner("Widget.h")["uht"])
        obj = dict(arguments=["-DEXISTING=0"])
        index.expand(obj, ["Alpha"])
        self.assertEqual(obj["include_dirs"], list(map(str, [a, generated, b, c])))
        self.assertIn("-DBETA_API=DLLIMPORT", obj["arguments"])
        self.assertIn("-DONLYHEADERS_API=DLLIMPORT", obj["arguments"])
        self.assertIn("-DONLYHEADERS_NON_ATTRIBUTED_API=DLLIMPORT", obj["arguments"])
        self.assertIn("-DVISIBLE_THROUGH_HEADER=1", obj["arguments"])
        self.assertNotIn("-DUNUSED_API=DLLIMPORT", obj["arguments"])
        self.assertNotIn("-DEXISTING=2", obj["arguments"])
        self.assertEqual(list(index.public_dependencies(["Alpha"])), ["Alpha", "Beta"])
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

    def test_second_script_header_keeps_the_reflection_probe(self):
        names = ["GarbageCollection.h", "Reload.h", "GeneratedCppIncludes.h"]
        registered = [dict(module="CoreUObject", include="UObject/" + h, header="UE/UObject/" + h) for h in names]
        prelude = [Path(item["header"]) for item in registered]
        obj = dict(module="CoreUObject", include="UObject/Object.h", header="UE/UObject/Object.h")
        types = dict(module="Core", include="CoreTypes.h", header="Core/CoreTypes.h")
        base = dict(module="Core", include="CoreMinimal.h", header="Core/CoreMinimal.h")
        owner = dict(modules=["Core", "CoreUObject"], matches=[base, obj, types])
        registration = dict(owner, matches=[types, *registered, base, obj])
        self.assertEqual(native_probe_headers(owner, owner, prelude),
                         native_probe_headers(registration, owner, prelude))
        self.assertEqual(native_probe_headers(dict(modules=["Core"], matches=[base]), owner, prelude),
                         [Path(base["header"])])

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

    def test_compact_scan_reports_follow_both_outputs_and_isolate_edits(self):
        class Build:
            file_hash = staticmethod(digest)

        a, b = self.module("First"), self.module("Other")
        trace, deps = self.root / "trace.log", self.root / "scan.d"
        scan = dict(trace=trace, dependencies=deps)
        index = self.index()

        def read():
            return index.scan_report(Build(), scan, lambda p: p.read_text().splitlines())

        trace.write_text(f". {a / 'Entry.h'}\n", encoding="utf-8")
        deps.write_text("A.h\n")
        original = trace.stat().st_mtime_ns
        with patch.object(index, "entries_for_trace", wraps=index.entries_for_trace) as parse:
            items, missing = read()
            self.assertEqual(missing, ("A.h",))
            items[0]["module"] = "Edited"
            self.assertEqual(read()[0][0]["module"], "First")
            self.assertEqual(parse.call_count, 1)
            deps.write_text("B.h\n")
            self.assertEqual(read()[1], ("B.h",))
            trace.write_text(f". {b / 'Entry.h'}\n", encoding="utf-8")
            os.utime(trace, ns=(original, original))
            self.assertEqual(read()[0][0]["module"], "Other")
            self.assertEqual(parse.call_count, 3)

    def test_parent_components_still_resolve_each_scan(self):
        class Build:
            file_hash = staticmethod(digest)

        root = self.module("First")
        (root / "Sub").mkdir()
        (root / "Entry.h").touch()
        trace = self.root / "trace.log"
        trace.write_text(f". {root / 'Sub/../Entry.h'}\n", encoding="utf-8")
        index = self.index()
        entries, _ = index.scan_report(Build(), dict(trace=trace, dependencies=trace), lambda p: [])
        self.assertEqual(entries[0]["module"], "First")
        self.assertFalse(index.scan_reports)

    def test_automatic_map_follows_reverse_includes_through_textual_files(self):
        core = self.module("Core")
        trace = self.module("TraceLog")
        game = self.module("Game")
        self.target["Modules"]["Core"]["PublicDependencyModules"] = ["TraceLog"]
        self.target["Modules"]["Game"]["PublicDependencyModules"] = ["Core"]
        a, b, c = core / "Platform.h", trace / "Config.h", game / "Game.h"
        for p in (a, b, c):
            p.write_text("#pragma once\n")
        middle = self.root / "Game.generated.h"
        sample = self.root / "trace.txt"
        # The last include is reported by -fshow-skipped-includes. It is
        # absent from TraceLog's public UBT dependencies but required by Clang.
        sample.write_text(f". {c}\n.. {a}\n... {b}\n.... {middle}\n..... {a}\n")
        selected = ["Core", "Game", "TraceLog"]
        mapping, info = generate(self.target, selected, [sample], transitive=True, automatic=True)
        self.assertEqual(list(info["entries"]), ["Core", "Game"])
        self.assertNotIn("UETraceLog", mapping)
        self.assertIn("use UECore", mapping)
        self.assertEqual(info["textual_modules"], {"TraceLog": "include cycle: Core -> TraceLog -> Core"})
        self.assertIn("include cycle", info["textual"][b.as_posix()])
        sample.write_text(f". {c}\n.. {a}\n... {b}\n")
        again, info = generate(self.target, selected, [sample], transitive=True, automatic=True)
        self.assertIn("module UETraceLog", again)
        self.assertFalse(info["textual_modules"])

    def test_only_affected_automatic_slate_imports_stay_textual(self):
        slate = self.module("Slate")
        slate_core = self.module("SlateCore")
        inputs = self.module("InputCore")
        details = self.module("PropertyEditor")
        action = slate / "Framework/Commands/UIAction.h"
        events = slate_core / "Input/Events.h"
        key = inputs / "InputCoreTypes.h"
        editor = details / "PropertyEditorModule.h"
        for p in (action, events, key, editor):
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text("#pragma once\n")
        self.target["Modules"]["SlateCore"]["PublicDependencyModules"] = ["InputCore"]
        trace = self.root / "trace.txt"
        trace.write_text(f". {events}\n.. {key}\n. {editor}\n.. {action}\n... {events}\n")
        pair = ["SlateCore", "InputCore", "PropertyEditor"]
        mapping, info = generate(self.target, pair, [trace], automatic=True)
        self.assertEqual(list(info["entries"]), ["SlateCore"])
        self.assertEqual(set(info["textual_modules"]), {"PropertyEditor", "InputCore"})
        self.assertNotIn("use UEInputCore", mapping)
        self.assertFalse(generate(self.target, pair, [trace])[1]["textual_modules"])
        trace.write_text(f". {events}\n. {key}\n. {editor}\n")
        self.assertFalse(generate(self.target, pair, [trace], automatic=True)[1]["textual_modules"])

    def test_discovery_cache_rejects_nontrivial_preprocessor_inputs(self):
        src = self.root / "test.cpp"
        single = '#include "Blueprint/UserWidget.h"\n'
        src.write_bytes((single + 'int f() { return 42; }\n').encode())
        self.assertEqual(plain_prefix(src), single)
        for case in ['#include HEADER\n', '#if 0\n' + single + '#endif\n',
                     single + 'int x;\n#include "Other.h"\n', single + '%:include "Other.h"\n',
                     single + '??=include "Other.h"\n', single + '#define LOCAL 1\n',
                     single + '??/\n%:include "Other.h"\n',
                     single + 'int x;\\ \t\r\nint y;\n', single + 'int x;\\\nint y;\n',
                     '// comment\\\n' + single, '/* tail */\n' + single + 'x\\',
                     single + '%\\\n:include "Other.h"\n',
                     single + '\\\n#include "Other.h"\n']:
            src.write_bytes(case.encode())
            self.assertIsNone(plain_prefix(src), case)

    def test_plain_function_expressions_reuse_include_scan(self):
        src = self.root / "test.cpp"
        prefix = '\r\n#include "Types.h"\r\n \r\n#include "Blueprint/UserWidget.h"\r\n'
        for body in ('int f() { return ok() ? 1 : -1; }', 'int f(int n) { return n % 7; }',
                     'void f() { printf("%d", 42); }', r'auto s = "{\"score\":2}";',
                     r'auto s = "a\nb\\c";'):
            src.write_bytes((prefix + body).encode("utf-8-sig"))
            self.assertEqual(plain_prefix(src), prefix)

    def test_scan_prefix_accepts_only_simple_body_guards(self):
        src = self.root / "Preview.cpp"
        prefix = '#include "Preview.h"\n'
        for body in ('#if WITH_EDITORONLY_DATA\n    bIsEditorOnlyActor = true;\n#endif\n',
                     'void Tick() {\n #ifdef PLATFORM_WINDOWS\n#if !WITH_EDITOR\nf();\n'
                     '#elif ENABLE_DEBUG\nh();\n#else\ng();\n#endif\n#endif // windows\n}\n'):
            src.write_bytes((prefix + body).encode())
            self.assertEqual(plain_prefix(src), prefix)
        for body in ('#if WITH_EDITOR\n#include "X.h"\n#endif\n',
                     '#ifdef WITH_EDITOR\n#include M\n#endif\n',
                     '#if __has_include("X.h")\n#endif\n',
                     '#if WITH_EDITOR\n#define M 1\n#endif\n',
                     '#if WITH_EDITOR\n#pragma once\n#endif\n',
                     '#if WITH_EDITOR\n%:include "X.h"\n#endif\n',
                     '#if WITH_EDITOR\n#endif // hi\n#include "Y.h"\n',
                     '#if WITH_EDITOR\n', '#endif\n', '#if A\n#else\n#else\n#endif\n',
                     '#if A\n#else\n#elif B\n#endif\n', '#ifndef X\n#line 42\n#endif\n'):
            src.write_bytes((prefix + body).encode())
            self.assertIsNone(plain_prefix(src), body)

    def test_scan_prefix_keeps_comment_bytes_and_all_literal_includes(self):
        src = self.root / "test.cpp"
        prefix = ('// 说明\n#include "X.h" // first\n'
                  '/* multi\nline */\r\n#include <Example/Item.h>\r\n')
        src.write_bytes((prefix + '/* body */ int f() { return 1; }').encode("utf-8-sig"))
        self.assertEqual(plain_prefix(src), prefix)
        src.write_bytes((prefix + 'int x;\n#define PICK 1\n').encode())
        self.assertIsNone(plain_prefix(src))
        src.write_bytes(b'// \xff\n#include "X.h"\n')
        self.assertIsNone(plain_prefix(src))

    def sdk(self, name):
        folder = self.root / name
        folder.mkdir()
        self.target["Modules"][name] = dict(Type="External", Directory=str(folder),
            PublicIncludePaths=[], PublicDependencyModules=[], PublicDefinitions=["SDK_VALUE=42"],
            PublicSystemIncludePaths=[str(folder)])
        return folder

    def test_sdk_match_requires_an_observed_public_header_and_a_declared_external_dependency(self):
        public = self.module("Front")
        sdk = self.sdk("Library")
        self.target["Modules"]["Front"]["PrivateDependencyModules"] = ["Library"]
        header = public / "Front.h"
        private = public.parent / "Private"
        private.mkdir()
        hidden = private / "Private.h"
        hidden.write_text('#include <Nested.h>\n')
        header.write_text('#include "Different.h"\n')
        (sdk / "Nested.h").touch()
        index = self.index()
        with self.assertRaisesRegex(ValueError, "No UE public header"):
            index.owner("Nested.h")
        self.assertIsNone(index.nested_system_module("Nested.h", ["Front"], lambda: [header, hidden]))
        header.write_text('  # include <Nested.h> // SDK\n')
        self.assertEqual(index.nested_system_module("Nested.h", ["Front"], lambda: [header]), "Library")
        self.assertIsNone(index.nested_system_module("../Library/Nested.h", ["Front"], lambda: [header]))
        self.assertIsNone(index.nested_system_module(str(sdk / "Nested.h"), ["Front"], lambda: [header]))
        self.module("Wrapper")
        wrapper = self.target["Modules"]["Wrapper"]
        self.assertIsNone(self.index().nested_system_module("Nested.h", ["Wrapper"], lambda: [header]))
        for field in ("PublicDependencyModules", "PublicIncludePathModules"):
            wrapper[field] = ["Front"]
            self.assertEqual(self.index().nested_system_module("Nested.h", ["Wrapper"], lambda: [header]), "Library")
            self.assertIsNone(self.index().nested_system_module("Nested.h", ["Wrapper"], lambda: []))
            wrapper[field] = []
        self.target["Modules"]["Front"]["PrivateDependencyModules"] = []
        self.assertIsNone(self.index().nested_system_module("Nested.h", ["Front"], lambda: [header]))

    def test_header_only_sdk_requires_a_public_include_and_an_external_module(self):
        front = self.module("Front")
        header = front / "Front.h"
        header.write_text('#include "Contract.h"\n')
        sdk = self.sdk("Interface")
        (sdk / "Contract.h").touch()
        owner = self.target["Modules"]["Front"]
        owner["PrivateIncludePathModules"] = ["Interface"]
        index = self.index()
        self.assertEqual(index.nested_system_module("Contract.h", ["Front"], lambda: [header]), "Interface")
        self.assertIsNone(index.nested_system_module("Contract.h", ["Front"], lambda: []))
        self.assertNotIn("Interface", index.compile_modules(["Front"]))
        with self.assertRaisesRegex(ValueError, "No UE public header"):
            index.owner("Contract.h")
        owner["PrivateDependencyModules"] = ["Interface"]
        self.assertEqual(self.index().nested_system_module("Contract.h", ["Front"], lambda: [header]), "Interface")
        self.target["Modules"]["Interface"]["Type"] = "CPlusPlus"
        self.assertIsNone(self.index().nested_system_module("Contract.h", ["Front"], lambda: [header]))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_nested_sdk_only_expands_header_inputs_and_rechecks_ambiguity(self):
        public = self.module("Front")
        sdk, shadow = self.sdk("Library"), self.sdk("Other")
        self.target["Modules"]["Front"]["PrivateIncludePathModules"] = ["Library"]
        self.target["Modules"]["Front"]["PrivateDependencyModules"] = ["Other"]
        (public / "Front.h").write_text('#pragma once\n#include <Nested.h>\n')
        (sdk / "Nested.h").write_text('#pragma once\nconstexpr int Number = SDK_VALUE;\n')
        dll = self.root / "Binaries/Win64/UnrealEditor-Front.dll"
        lib = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/Front/UnrealEditor-Front.lib"
        for path in (dll, lib):
            path.parent.mkdir(parents=True)
            path.touch()
        self.target["Binaries"].append(dict(Type="DynamicLinkLibrary", File=str(dll), Modules=["Front"]))
        (self.root / "target.json").write_text(json.dumps(self.target))
        (self.root / "uht.json").write_text(json.dumps(self.uht))
        source = self.root / "Use.cpp"
        source.write_text('#include "Front.h"\nstatic_assert(Number == 42);\n')
        plan = self.root / "plan.json"
        plan.write_text(json.dumps(dict(version=1, directory=".", cache="cache",
            worker=os.environ["UECLING_TEST_WORKER"],
            objects=[dict(id="Use", source="Use.cpp", arguments=["-std=c++20"])],
            win64_ue_modules=dict(ubt="target.json", uht="uht.json", header_modules=True))))
        entry = build_plan(plan, None, None, lambda s: None)["ue_modules"]["Use"]
        self.assertEqual(entry["modules"], ["Front"])
        self.assertEqual(entry["header_dependencies"], ["Library"])
        self.assertEqual(entry["libraries"], [str(lib)])
        (shadow / "Nested.h").touch()
        with self.assertRaisesRegex(ValueError, "Ambiguous nested UE system include"):
            build_plan(plan, None, None, lambda s: None)
        source.write_text('#include "Nested.h"\n')
        with self.assertRaisesRegex(ValueError, "No UE public header"):
            build_plan(plan, None, None, lambda s: None)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_nested_public_headers_do_not_add_link_dependencies(self):
        top, view, leaf, shadow = map(self.module, ("Widget", "View", "Leaf", "Shadow"))
        self.target["Modules"]["Widget"]["PrivateDependencyModules"] = ["View", "Shadow"]
        self.target["Modules"]["Leaf"]["PublicDefinitions"] = ["LEAF_NUMBER=42"]
        (top / "Widget.h").write_text('#pragma once\n#include "View.h"\n')
        (view / "View.h").write_text('#pragma once\n#include "Leaf.h"\n')
        (leaf / "Leaf.h").write_text("#pragma once\nconstexpr int N = LEAF_NUMBER;\n")
        dll = self.root / "Binaries/Win64/UnrealEditor-Widget.dll"
        lib = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/Widget/UnrealEditor-Widget.lib"
        for path in (dll, lib):
            path.parent.mkdir(parents=True)
            path.touch()  # Only the entry module has a library. Compile only.
        self.target["Binaries"].append(dict(Type="DynamicLinkLibrary", File=str(dll), Modules=["Widget"]))
        (self.root / "target.json").write_text(json.dumps(self.target))
        (self.root / "uht.json").write_text(json.dumps(self.uht))
        scripts = self.root / "Scripts"
        scripts.mkdir()
        src = scripts / "Use.cpp"
        src.write_text('#include "Widget.h"\nstatic_assert(N == 42);\nint f(){return N;}\n')
        plan = self.root / "plan.json"
        plan.write_text(json.dumps(dict(version=1, directory="Scripts", cache="../cache",
            worker=os.environ["UECLING_TEST_WORKER"],
            objects=[dict(id="Use", source="Use.cpp", arguments=["-std=c++20"])],
            win64_ue_modules=dict(ubt="../target.json", uht="../uht.json", header_modules=True))))
        entry = build_plan(plan, None, None, lambda s: None)["ue_modules"]["Use"]
        self.assertEqual(entry["modules"], ["Widget"])
        self.assertEqual(entry["header_dependencies"], ["View", "Leaf"])
        self.assertEqual(entry["libraries"], [str(lib)])
        self.assertEqual(entry["pcm_candidates"], ["Widget"])
        src.write_text('#include "Widget.h"\nint f(){return N+1;}\n')
        log = []
        build_plan(plan, None, None, log.append)
        self.assertEqual(sum(line.startswith("reused native-map-") for line in log), 3)
        self.assertEqual(entry["pcm_target"], "Win64_Editor")
        self.assertFalse(entry["header_sizes"])  # Explicit profiles keep the original default.
        self.assertNotIn("{ size ", Path(entry["header_module_map"]).read_text())
        cfg = json.loads(plan.read_text())
        cfg["win64_ue_modules"]["header_sizes"] = "false"
        plan.write_text(json.dumps(cfg))
        with self.assertRaisesRegex(ValueError, "header_sizes must be a boolean"):
            build_plan(plan, None, None, log.append)
        cfg["win64_ue_modules"]["header_sizes"] = True
        plan.write_text(json.dumps(cfg))
        lazy = build_plan(plan, None, None, log.append)["ue_modules"]["Use"]
        self.assertTrue(lazy["header_sizes"])
        self.assertEqual(lazy["pcm_candidates"], entry["pcm_candidates"])
        self.assertNotEqual(lazy["header_module_map"], entry["header_module_map"])
        self.assertIn("{ size ", Path(lazy["header_module_map"]).read_text())
        self.assertTrue(list((self.root / "cache/pcm").glob("Win64_Editor-*/**/*.pcm")))
        (shadow / "Leaf.h").write_text("#pragma once\nconstexpr int N = 7;\n")
        with self.assertRaisesRegex(ValueError, "Ambiguous UE include"):
            build_plan(plan, None, None, log.append)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_target_packing_reaches_the_pcm_and_the_consuming_script(self):
        public = self.module("Widget")
        (public / "Widget.h").write_text("#pragma once\nstruct FHeader { char Tag; double Value; };\n"
                                         "constexpr int StorageFlag = _DISABLE_EXTENDED_ALIGNED_STORAGE;\n")
        dll = self.root / "Binaries/Win64/UnrealEditor-Widget.dll"
        lib = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development/Widget/UnrealEditor-Widget.lib"
        for path in (dll, lib):
            path.parent.mkdir(parents=True)
            path.touch()  # Only compile the consumer. No DLL is linked here.
        self.target["Binaries"].append(dict(Type="DynamicLinkLibrary", File=str(dll), Modules=["Widget"]))
        (self.root / "target.json").write_text(json.dumps(self.target))
        (self.root / "uht.json").write_text(json.dumps(self.uht))
        source = self.root / "Use.cpp"
        rsp = self.root / "Game.Shared.rsp"
        plan = self.root / "plan.json"
        plan.write_text(json.dumps(dict(version=1, cache="cache", worker=os.environ["UECLING_TEST_WORKER"],
            inputs=[rsp.name], objects=[dict(id="Use", source=source.name, arguments=["-std=c++20"])],
            win64_ue_modules=dict(ubt="target.json", uht="uht.json", header_modules=True))))
        for n in (8, 4):
            rsp.write_text(f"/Zp{n}\n/D_DISABLE_EXTENDED_ALIGNED_STORAGE\n")
            source.write_text('#include "Widget.h"\nstruct FScript { char Tag; double Value; };\n'
                              'static_assert(StorageFlag == 1 && _DISABLE_EXTENDED_ALIGNED_STORAGE == 1);\n'
                              f'static_assert(__builtin_offsetof(FHeader, Value) == {n});\n'
                              f'static_assert(__builtin_offsetof(FScript, Value) == {n});\n')
            log = []
            result = build_plan(plan, None, None, log.append)
            self.assertIn("Widget", result["ue_modules"]["Use"]["pcm_candidates"])
            self.assertIn("built obj-Use", log)
            self.assertTrue(list((self.root / "cache/pcm").rglob("*.pcm")))
            log.clear()
            build_plan(plan, None, None, log.append)
            self.assertIn("reused obj-Use", log)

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
        cfg["header_sizes"] = True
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
        # Changing unrelated export metadata should re-run the probe but
        # preserve the exact module map, compiled object and PCM files.
        old_map = Path(found["header_module_map"])
        stamp = old_map.stat().st_mtime_ns
        (self.root / "target.json").write_text(json.dumps(dict(self.target, ExtraMetadata=1)))
        (self.root / "uht.json").write_text(json.dumps(dict(self.uht, ExtraMetadata=2)))
        updated, log = run()
        self.assertTrue(any(line.startswith("built native-map-") for line in log))
        self.assertEqual(Path(updated["header_module_map"]), old_map)
        self.assertEqual(old_map.stat().st_mtime_ns, stamp)
        self.assertIn("reused obj-Lookup", log)
        self.assertEqual(module_files(), initial)

        # Code-only guards require recompiling the object but introduce no new includes.
        src.write_text(prefix + 'int f(){\n#if WITH_EDITORONLY_DATA\nreturn N+1;\n#else\nreturn N+2;\n#endif\n}\n')
        _, log = run()
        self.assertIn("reused include-scan-Lookup", log)
        self.assertIn("built obj-Lookup", log)
        self.assertEqual(module_files(), initial)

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
