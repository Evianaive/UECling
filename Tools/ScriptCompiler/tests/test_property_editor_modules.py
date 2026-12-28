"""Opt in the observed toolkit boundary only. Keep incompatible input graphs textual."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from GenerateHeaderModules import generate, property_preambles


class PropertyEditorModules(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        modules = {}
        for name in ("Core", "CoreUObject", "SlateCore", "Engine", "UnrealEd",
                     "WidgetRegistration", "PropertyEditor"):
            directory = self.root / name
            public = directory / "Public"
            public.mkdir(parents=True)
            modules[name] = dict(Type="CPlusPlus", Directory=str(directory),
                                 PublicIncludePaths=[str(public)], PublicDependencyModules=[])
        modules["UnrealEd"]["PublicDependencyModules"] = ["WidgetRegistration"]
        modules["PropertyEditor"]["PublicDependencyModules"] = ["Engine"]
        self.target = dict(Name="DemoEditor", Platform="Win64", Configuration="Development", Modules=modules)
        self.preambles = property_preambles(self.root)
        self.trace = self.root / "trace.txt"
        self.prefix = [("Core", "CoreMinimal.h", 1), ("CoreUObject", "UObject/Object.h", 1),
                       ("SlateCore", "Types/ReflectionMetadata.h", 1), ("Core", "Types.h", 2),
                       ("Engine", "World.h", 1), ("WidgetRegistration", "Extra.h", 1),
                       ("UnrealEd", "Editor.h", 1)]
        self.api = ("PropertyEditor", "PropertyEditorModule.h", 1)
        self.helpers = ("PropertyEditor", "PropertyCustomizationHelpers.h", 1)
        self.view = ("PropertyEditor", "IDetailsView.h", 1)
        self.toolkit = [("UnrealEd", "Toolkits/BaseToolkit.h", 1),
                        ("WidgetRegistration", "ToolkitBuilder.h", 2),
                        ("PropertyEditor", "IDetailsView.h", 3)]
        self.pair = [self.api, ("PropertyEditor", "IDetailsView.h", 2), self.view, self.helpers,
                     ("Engine", "Materials/MaterialInterface.h", 2)]

    def render(self, trace, *, enabled=True, sizes=True):
        lines = []
        for module, filename, level in self.prefix + trace:
            file = self.root / module / "Public" / filename
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_text("#pragma once\n")
            lines.append("." * level + " " + str(file))
        self.trace.write_text("\n".join(lines), encoding="utf8")
        return generate(self.target, list(self.target["Modules"]), [self.trace], automatic=True,
                        win32_imports=False, with_ue_reflection=False, header_sizes=sizes,
                        property_headers=self.preambles if enabled else None)

    def test_installed_driver_and_out_of_tree_driver_share_packaged_headers(self):
        plugin = Path(__file__).resolve().parents[3]
        rules = (plugin / "Config/FilterPlugin.ini").read_text(encoding="utf-8-sig").splitlines()
        self.assertIn("/Tools/ScriptCompiler/ModuleHeaders/*.h", rules)
        directory = self.root / "Plugins/UECling/Tools/ScriptCompiler/ModuleHeaders"
        directory.mkdir(parents=True)
        self.assertEqual(set(self.preambles), {"API", "Helpers"})
        for src in self.preambles.values():
            (directory / src.name).write_bytes(src.read_bytes())
        installed = property_preambles(self.root)
        self.assertEqual(installed, {k: directory / v.name for k, v in self.preambles.items()})
        installed["API"].write_bytes(b"// another plugin generation")
        self.assertEqual(property_preambles(self.root)["API"], self.preambles["API"])

    def test_split_explicit_entries_keep_details_and_unrelated_modules_unchanged(self):
        old, previous = self.render(self.toolkit + self.pair, enabled=False)
        new, report = self.render(self.toolkit + self.pair)
        self.assertTrue(new.startswith(old))
        self.assertEqual(new.count("explicit module "), 2)
        self.assertNotIn("IDetailsView.h", new)
        self.assertNotIn("module UESlateCore", new)
        self.assertNotIn("PropertyEditor", report["textual_modules"])
        self.assertIn("PropertyEditor", previous["textual_modules"])
        modules = report["explicit_submodules"]["PropertyEditor"]
        self.assertEqual([Path(p).name for p in modules["API"]],
                         ["PropertyEditorAPI.h", "PropertyEditorModule.h"])
        self.assertEqual([Path(p).name for p in modules["Helpers"]],
                         ["PropertyEditorHelpers.h", "PropertyCustomizationHelpers.h"])
        self.assertNotEqual(report["declarations_sha256"], previous["declarations_sha256"])
        plain, info = self.render(self.toolkit + self.pair, sizes=False)
        self.assertEqual(report["declarations_sha256"], info["declarations_sha256"])
        self.assertNotIn("size ", plain)

    def test_no_promotion_without_exact_toolkit_and_visibility_order(self):
        for trace in (self.pair, self.toolkit[:-1] + self.pair,
                      self.pair + self.toolkit, [self.view] + self.toolkit + self.pair,
                      self.toolkit + self.pair[:-2], self.toolkit + self.pair[:-1],
                      self.toolkit + self.pair + [("PropertyEditor", "Other.h", 1)]):
            with self.subTest(trace=trace):
                mapping, report = self.render(trace)
                self.assertNotIn("module UEPropertyEditor", mapping)
                self.assertIn("PropertyEditor", report["textual_modules"])

    def test_preserve_old_graph_if_existing_pcm_reaches_the_new_headers(self):
        trace = self.toolkit + self.pair + [
            ("Engine", "World.h", 1), ("UnrealEd", "Other.h", 2),
            ("PropertyEditor", "PropertyCustomizationHelpers.h", 3)]
        mapping, report = self.render(trace)
        self.assertNotIn("module UEPropertyEditor", mapping)
        self.assertIn("PropertyEditor", report["textual_modules"])

    def test_preimport_must_not_leak_engine_into_a_previously_narrower_scope(self):
        self.prefix = [entry for entry in self.prefix if entry[0] != "Engine"]
        mapping, report = self.render(self.toolkit + self.pair + [("Engine", "World.h", 1)])
        self.assertNotIn("module UEPropertyEditor", mapping)
        self.assertIn("PropertyEditor", report["textual_modules"])

    def test_other_targets_keep_previous_policy(self):
        self.target["Name"] = "DemoClient"
        mapping, report = self.render(self.toolkit + self.pair)
        self.assertNotIn("module UEPropertyEditor", mapping)
        self.assertIn("PropertyEditor", report["textual_modules"])


if __name__ == "__main__":
    unittest.main()
