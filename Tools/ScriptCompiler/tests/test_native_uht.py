"""Exercise UHT selection, output ownership, fallback and script diagnostics without UE."""
import copy
import hashlib
from pathlib import Path
import sys
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import NativeUht
import NativeUhtPlan
from BuildTypedScripts import collect_diagnostics


class UhtTests(unittest.TestCase):
    def test_guarded_ubt_uses_one_log_even_without_a_resident_host(self):
        plan = self.root / "script.uhtmanifest"
        build = SimpleNamespace(report=Mock())
        def run(args, **options):
            self.assertIn("-Mode=UnrealHeaderTool", args)
            self.assertIn("-NoLog", args)
            self.assertFalse(any(str(arg).startswith("-Log=") for arg in args))
            self.assertEqual(options["stderr"], NativeUht.subprocess.STDOUT)
            options["stdout"].write("UHT test diagnostic")
            return SimpleNamespace(returncode=6)
        with patch.object(NativeUht, "_locked_inputs"), \
             patch("NativeUhtHost.environment", return_value={}), \
             patch.object(NativeUht.subprocess, "run", side_effect=run):
            status, log = NativeUht._run(build, "dotnet", "ubt", "project", plan, self.stamp, {}, {}, {})
        self.assertEqual(status, 6)
        self.assertEqual(log, self.root / "generator.log")
        self.assertIn("UHT test diagnostic", log.read_text(encoding="utf8"))

    def test_only_project_settings_race_restarts_registration_once(self):
        build = SimpleNamespace(report=Mock())
        error = NativeUht._ProjectEngineChanged("changed")
        params = (build, {}, self.header, {})
        with patch.object(NativeUht, "_generate_once", side_effect=[error, "fresh"]) as run:
            result = NativeUht.generate(*params, iter([self.header]), split=True)
            self.assertEqual(result, "fresh")
            self.assertEqual(run.call_count, 2)
            self.assertEqual(run.call_args_list[0], run.call_args_list[1])
            self.assertEqual(run.call_args.args[-1], (self.header,))
            self.assertTrue(run.call_args.kwargs["split"])
        with patch.object(NativeUht, "_generate_once", side_effect=error) as run:
            with self.assertRaises(NativeUht._ProjectEngineChanged):
                NativeUht.generate(*params)
            self.assertEqual(run.call_count, 2)
        with patch.object(NativeUht, "_generate_once", side_effect=ValueError("invalid script")) as run:
            with self.assertRaisesRegex(ValueError, "invalid script"):
                NativeUht.generate(*params)
            run.assert_called_once()

    def test_map_paths_are_not_registration_inputs(self):
        normal = NativeUht._registration_config
        section = b"[/Script/EngineSettings.GameMapsSettings]\r\n"
        for key in (b"EditorStartupMap", b"GameDefaultMap"):
            a = key + b"=/Engine/Maps/Entry.Entry"
            b = key + b"=/Game/Levels/Other_2.Other_2"
            ini = b"\xef\xbb\xbf" + section + a + b"\r\nOther=1\n"
            self.assertEqual(normal(ini), normal(ini.replace(a, b)))
            self.assertNotEqual(normal(ini), normal(ini.replace(b"Other=1", b"Other=2")))
            for prefix in (b"", b"[Other]\n", section + b" [Other]\n", section + b"+",
                           section + b"Other=\\\r\n", b"\x00" + section):
                self.assertNotEqual(normal(prefix + a), normal(prefix + b))
            for suffix in (b"?mode=test", b" ;comment", b"+", b"\\\nNext"):
                self.assertNotEqual(normal(section + a + suffix), normal(section + b + suffix))
        path = self.root/"DefaultEngine.ini"
        self.assertIsNone(NativeUht._project_engine_stamp(path))
        path.write_bytes(b"")
        self.assertIsNotNone(NativeUht._project_engine_stamp(path))

    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.header = self.root/"With Spaces"/"Probe.h"
        self.header.parent.mkdir()
        self.directory = self.root/"build"
        self.stamp = "c"*64

    def write(self, members, base="UObject"):
        self.header.write_text(f'''#pragma once
#include "UObject/Object.h"
#include "Probe.generated.h"
UCLASS(BlueprintType)
class UProbe : public {base}
{{
    GENERATED_BODY()
public:
    {members}
}};
''', encoding="utf-8")
        return self.header

    def test_routing(self):
        for members in ("UPROPERTY() float Value;", "UPROPERTY() int32 Value = 7;",
                        "UFUNCTION(BlueprintCallable) int32 Compute(int32 Delta) const;",
                        "UFUNCTION() int32 Foo() { return 1; }"):
            with self.subTest(members=members):
                self.assertFalse(NativeUht.use_uht(self.write(members)))
        for members in ("UPROPERTY() double Value;", "UPROPERTY() TArray<FString> Values;",
                        "UFUNCTION() void Assign(const FString& In, bool& Out);",
                        "UFUNCTION() int32 Compute(int32 X, int32 Y) const;",
                        "UFUNCTION(BlueprintImplementableEvent) void Ready();",
                        "UPROPERTY(Transient) int32 Score;", "UFUNCTION() static int32 Count();",
                        "UPROPERTY() int32 Values[2];", "UPROPERTY() FUnknownScriptField Invalid;"):
            with self.subTest(members=members):
                self.assertTrue(NativeUht.use_uht(self.write(members)))
        self.assertFalse(NativeUht.use_uht(self.header, "typed"))
        self.assertTrue(NativeUht.use_uht(self.header, "uht"))
        with self.assertRaises(ValueError):
            NativeUht.use_uht(self.header, "typo")

    def test_manifest_does_not_mutate_inputs(self):
        target = dict(TargetSettings={}, Modules=[
            dict(Name="ClingRuntime", SaveExportedHeaders=True, PublicHeaders=["host.h"]),
            dict(Name="CoreUObject", SaveExportedHeaders=True, PrivateHeaders=["private.h"])],
            UhtPlugins=["host.generator"], ExternalDependenciesFile="host.deps")
        backup = copy.deepcopy(target)
        plan = NativeUht.make_manifest(target, "SampleScripts", self.header, self.directory)
        self.assertEqual(target, backup)
        self.assertFalse(plan["UhtPlugins"])
        self.assertFalse(plan["TargetSettings"]["EnableInputCacheWrite"])
        self.assertFalse(plan["TargetSettings"]["EnableInputCacheRead"])
        self.assertTrue(Path(plan["ExternalDependenciesFile"]).is_relative_to(self.directory))
        owners = [m for m in plan["Modules"] if m["SaveExportedHeaders"]]
        self.assertEqual(len(owners), 1)
        module = owners[0]
        self.assertEqual(module["PublicHeaders"], [str(self.header)])
        self.assertEqual(module["PrivateHeaders"], [])
        self.assertTrue(Path(module["GeneratedCPPFilenameBase"]).is_relative_to(self.directory))
        self.assertTrue(Path(module["OutputDirectory"]).is_relative_to(self.directory))
        child = self.header.parent / "Nested" / "Board.h"
        multi = NativeUht.make_manifest(target, "SampleScripts", self.header, self.directory, [child])
        self.assertEqual(multi["Modules"][-1]["BaseDirectory"], str(self.header.parent))
        self.assertEqual(multi["Modules"][-1]["PublicHeaders"], [str(self.header), str(child)])
        with self.assertRaisesRegex(ValueError, "unique"):
            NativeUht.make_manifest(target, "SampleScripts", self.header, self.directory, [child, child])
        for name in ("coreUOBJECT", "../Other", "Other/Sub"):
            with self.assertRaises(ValueError):
                NativeUht.make_manifest(target, name, self.header, self.directory)

    def test_static_registration_is_explicit(self):
        body = "static FRegisterCompiledInInfo Z_CompiledInDeferFile_Something{ a, b };"
        result = NativeUht._defer(body, "File")
        self.assertIn("static void UEClingRegisterFile()", result)
        self.assertLess(result.index("UEClingRegisterFile"), result.index(body))
        for unknown in ("", body + "\n" + body, body + "\nFRegisterCompiledInInfo extra;"):
            with self.assertRaises(ValueError):
                NativeUht._defer(unknown, "File")

    def index(self):
        return (f"UEClingUHT1\t{self.stamp}\t5\n"
                "core.h\tUObject\t\nwidget.h\tUUserWidget\t2,3\nparent.h\tUParent\t0,1\n"
                "navigation.h\tFNavigationMethod\t0\nother.h\tUOther\t\n")

    def test_index_preserves_dependencies_order_and_duplicate_owners(self):
        graph = NativeUhtPlan.NativeTypes(self.index(), self.stamp)
        modules = [dict(Name="CoreUObject", PublicHeaders=["Core.h"]),
                   dict(Name="UI", PublicHeaders=["widget.h"], PrivateHeaders=["parent.h", "navigation.h"]),
                   dict(Name="Unused", PublicHeaders=["other.h"])]
        saved = copy.deepcopy(modules)
        selected = graph.select('#include "Other.h"\nTObjectPtr<UUserWidget> UI; // UOther\n', modules)
        self.assertEqual([m["Name"] for m in selected], ["CoreUObject", "UI"])
        self.assertEqual(selected[1]["PrivateHeaders"], ["parent.h", "navigation.h"])
        self.assertEqual(modules, saved)
        both = NativeUhtPlan.NativeTypes(self.index().replace("UOther", "UUserWidget"), self.stamp)
        self.assertEqual(len(both.select("UUserWidget* UI;", modules)), 3)
        with self.assertRaises(ValueError):
            graph.select("", modules[:-1])

    def test_stale_or_corrupt_index_is_never_used(self):
        lines = self.index()
        for invalid in (lines.replace(self.stamp, "d"*64), lines.replace("2,3", "2,9"),
                        lines.replace("2,3", "-1"), lines.replace("widget.h", "core.h"),
                        lines.replace("UEClingUHT1", "v0"), lines.split("parent.h")[0], ""):
            with self.assertRaises(ValueError):
                NativeUhtPlan.NativeTypes(invalid, self.stamp)
        source = self.root/"index.tsv"
        source.write_text(lines, encoding="utf-8")
        with self.assertRaises(ValueError):
            NativeUhtPlan.load(source, "0"*64, self.stamp)
        digest = hashlib.sha256(source.read_bytes()).hexdigest()
        self.assertIn("UUserWidget", NativeUhtPlan.load(source, digest, self.stamp).types)

    def test_diagnostics_and_fallback(self):
        graph = NativeUhtPlan.NativeTypes(self.index(), self.stamp)
        log = self.root/"log"
        prefix = f"{self.header}(32): Error: Unable to find 'class', 'delegate', 'enum', or 'struct' with name "
        log.write_text(prefix + "'FUnknownField'\n", encoding="utf-8")
        self.assertTrue(graph.missing_only(self.header, log))
        data = {"diagnostics":[]}
        collect_diagnostics(SimpleNamespace(logs=[("generate", log)]), data)
        self.assertEqual(len(data["diagnostics"]), 1)
        item = data["diagnostics"][0]
        self.assertEqual((item["path"], item["line"], item["severity"]), (str(self.header), 32, "error"))
        for diagnostic in (prefix + "'UOther'", prefix.replace("Probe.h", "Engine.h") + "'FBadField'",
                           "unknown format", prefix + "'FBadField'\nsource(2): Error: Another issue"):
            log.write_text(diagnostic, encoding="utf-8")
            self.assertFalse(graph.missing_only(self.header, log))
