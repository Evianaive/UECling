"""SBP-specific public inputs extend, but never edit, a shared PCM generation."""
import copy
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from GenerateHeaderModules import import_library_path
import NativeEditorEnvironment as native
from ResolveUeModules import ModuleIndex
import ScriptModuleImports as imports


class ScriptModuleImports(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.target = dict(Platform="Win64", Configuration="Development", Name="LabEditor", Binaries=[], Modules={})
        self.manifest = dict(TargetName="LabEditor", Modules=[])
        self.core = self.module("Core")
        self.plugin = self.module("Panel", ("Game",), ("PANEL_VERSION=23",))
        self.game = self.module("Game", ("Core",))
        self.context = dict(identity="original", pcm=["original.pcm"], arguments=[
            "-fno-implicit-modules", "-fno-implicit-module-maps", "-fmodule-file=Core=original.pcm",
            "-DCORE_API=DLLIMPORT", "-I", str(self.core / "Public")],
            libraries=[self.library("Core")])
        self.search = SimpleNamespace(owner=lambda index, spelling: index.owner(spelling))

    def module(self, name, dependencies=(), defines=()):
        root = self.root / name
        directory = root / "Source" / name
        public = directory / "Public"
        generated = root / "Intermediate" / "Generated" / name
        dll = root / "Binaries" / "Win64" / f"UnrealEditor-{name}.dll"
        library = import_library_path(dll, name)
        for folder in (public, generated, dll.parent, library.parent):
            folder.mkdir(parents=True)
        dll.touch()
        library.touch()
        self.target["Modules"][name] = dict(Type="CPlusPlus", Directory=str(directory),
            PublicIncludePaths=[str(directory.parent), str(public)], PublicDefinitions=list(defines),
            PublicDependencyModules=list(dependencies))
        self.target["Binaries"].append(dict(Type="DynamicLinkLibrary", Modules=[name], File=str(dll)))
        self.manifest["Modules"].append(dict(Name=name, BaseDirectory=str(directory),
                                            OutputDirectory=str(generated), PrivateHeaders=[]))
        return directory

    def library(self, name):
        return ModuleIndex(self.target, self.manifest).library(name)

    def resolve(self, includes="", bases=(), env=None):
        return imports.bind(env or self.context, dict(includes=includes, bases=bases),
                            ModuleIndex(self.target, self.manifest), self.search, ["Core"], lambda _: None)

    def test_warm_script_paths_follow_the_current_request_inventory(self):
        header = self.plugin / "Public/Panel.h"
        header.touch()
        optional = self.plugin / "Optional"
        self.target["Modules"]["Panel"]["PublicIncludePaths"].append(str(optional))
        cache = self.root / "Cache"
        index = ModuleIndex(self.target, self.manifest)
        search = self.search
        search.expansions = {}

        def resolve():
            return imports.bind(self.context, dict(includes='#include "Panel.h"', bases=[]),
                                index, search, ["Core"], lambda _: None, cache=cache)

        def guarded(root, directory):
            self.assertEqual(directory, cache)
            return root if root == self.plugin / "Public" else None

        search.resolved_directory = guarded
        cold = self.resolve('#include "Panel.h"')
        self.assertEqual(resolve(), cold)
        self.assertFalse(search.expansions)  # A missing root must be probed again.
        optional.mkdir()
        self.assertIn(optional.as_posix(), resolve()["arguments"])
        optional.rmdir()
        self.assertEqual(resolve(), cold)

    def test_many_names_preserve_search_order_in_both_passes(self):
        roots = [self.root / f"Search Root {i}" for i in range(70)]
        names = [f"Nested/Item{i}.h" for i in range(12)]
        for root in (roots[0], roots[35], roots[-1]):
            (root / "Nested").mkdir(parents=True)
        for name in names[:-1]:
            (roots[-1] / name).touch()
        (roots[0] / names[1]).mkdir()  # A same-named directory is not a file.
        (roots[35] / names[1]).touch()

        def compare(order):
            expected = {name: next((p for p in order if (p / name).is_file()), None) for name in names}
            actual = imports._visible_roots(order, iter(names))
            self.assertEqual(list(actual), names)
            self.assertEqual(actual, expected)
            return actual

        first = compare(roots)
        self.assertIsNone(first[names[-1]])
        self.assertEqual(first[names[1]], roots[35])
        # No saved positive or negative may mask a newly inserted earlier root.
        earlier = self.root / "New"
        (earlier / "Nested").mkdir(parents=True)
        for name in (names[1], names[-1]):
            (earlier / name).touch()
        second = compare([earlier, *roots])
        self.assertEqual((second[names[1]], second[names[-1]]), (earlier, earlier))

    def test_unrelated_includes_and_comments_do_not_change_the_context(self):
        (self.plugin / "Public/Panel.h").touch()
        (self.core / "Public/Core.h").touch()
        result = self.resolve('// #include "Panel.h"\n/* #include <Panel.h> */\n#include "Core.h"\n'
                              '#include <vector>\n#include "Typo.h"\n#include "../Panel.h"\n')
        self.assertEqual(result, dict(self.context, script_modules=[]))

    def test_include_only_follows_public_edges_and_keeps_the_original_pins(self):
        (self.plugin / "Public/Panel.h").touch()
        original = copy.deepcopy(self.context)
        result = self.resolve('#include <Panel.h>\n#include "Panel.h"')
        self.assertEqual(self.context, original)
        self.assertEqual(result["script_modules"], ["Panel"])
        self.assertEqual(result["libraries"], [self.library(n) for n in ("Core", "Panel", "Game")])
        self.assertEqual(result["arguments"][:len(original["arguments"])], original["arguments"])
        self.assertEqual(result["pcm"], original["pcm"])
        self.assertNotEqual(result["identity"], original["identity"])
        for arg in ("-DPANEL_VERSION=23", "-DGAME_API=DLLIMPORT", "-DPANEL_NON_ATTRIBUTED_API=DLLIMPORT",
                    (self.game / "Public").as_posix(), (self.root / "Panel/Intermediate/Generated/Panel").as_posix()):
            self.assertIn(arg, result["arguments"])
        self.assertEqual(self.resolve('#include "Panel.h"', env=result), result)
        self.assertEqual(self.resolve('#include "Panel.h"')["identity"], result["identity"])

    def test_reflected_parent_disambiguates_but_cannot_shadow_an_existing_header(self):
        for root in (self.plugin, self.game):
            (root / "Public/Base.h").touch()
        with self.assertRaisesRegex(ValueError, "Ambiguous UE include"):
            self.resolve('#include "Base.h"')
        game = {"header": "Base.h", "class": "/Script/Game.MyBase"}
        panel = {"header": "Base.h", "class": "/Script/Panel.MyBase"}
        self.assertEqual(self.resolve('#include "Base.h"', [game])["script_modules"], ["Game"])
        with self.assertRaisesRegex(ValueError, "Conflicting native"):
            self.resolve(bases=[game, panel])
        (self.core / "Public/Base.h").touch()
        with self.assertRaisesRegex(ValueError, "header conflict"):
            self.resolve(bases=[game])

    def test_indirect_engine_dependency_can_be_a_plugin_link_input(self):
        (self.plugin / "Public/Panel.h").touch()
        self.target["Modules"]["Core"]["PublicDependencyModules"] = ["Game"]
        result = self.resolve('#include "Panel.h"')
        self.assertIn(self.library("Game"), result["libraries"])
        self.assertEqual(result["libraries"].count(self.library("Core")), 1)

    def test_wizard_header_requires_module_root_and_uht_confirmation(self):
        root = self.game / "Base.h"
        root.touch()
        game = {"header": "Base.h", "class": "/Script/Game.MyBase"}
        with self.assertRaisesRegex(ValueError, "No public header"):
            self.resolve(bases=[game])
        entry = self.manifest["Modules"][-1]
        entry["PrivateHeaders"].append(str(root))
        self.assertIn(self.game.as_posix(), self.resolve(bases=[game])["arguments"])
        private = self.game / "Private/Base.h"
        private.parent.mkdir()
        private.touch()
        entry["PrivateHeaders"].append(str(private))
        with self.assertRaisesRegex(ValueError, "No public header"):
            self.resolve(bases=[dict(game, header="Private/Base.h")])

    def test_visible_project_header_still_adds_link_inputs_and_checks_the_library(self):
        (self.game / "Public/Base.h").touch()
        self.context["arguments"].extend(["-I", str(self.game / "Public")])
        lib = self.library("Game")
        self.assertIn(lib, self.resolve('#include "Base.h"')["libraries"])
        Path(lib).unlink()
        with self.assertRaisesRegex(ValueError, "import library for Game"):
            self.resolve('#include "Base.h"')
        with self.assertRaisesRegex(ValueError, "Rebuild the Editor target"):
            self.resolve(bases=[{"header": "Base.h", "class": "/Script/Disabled.MyBase"}])

    def test_visible_custom_public_root_is_not_limited_to_uht_headers(self):
        api = self.plugin / "API"
        api.mkdir()
        (api / "Ordinary.hpp").touch()
        self.target["Modules"]["Panel"]["PublicIncludePaths"].append(str(api))
        self.context["arguments"].extend(["-I", str(api)])
        result = self.resolve('#include "Ordinary.hpp"')
        self.assertEqual(result["script_modules"], ["Panel"])
        self.assertIn(self.library("Panel"), result["libraries"])

    def test_adopted_environment_never_builds_an_independent_map(self):
        (self.plugin / "Public/Panel.h").touch()
        project = self.root / "Lab.uproject"
        project.touch()
        request = dict(includes='#include "Panel.h"', bases=[], adopted=copy.deepcopy(self.context))
        with patch.object(native, "editor_inputs", return_value=(
                "plan", {}, ModuleIndex(self.target, self.manifest), None)), \
                patch.object(native, "EDITOR_IMPORTS", ["Core"]), \
                patch.object(native, "verify_target") as verify, \
                patch.object(native, "prepare_resolved_inputs") as build:
            result = native.prepare(project, "unused", script=request,
                                    search=SimpleNamespace(begin=lambda: None, owner=self.search.owner))
        self.assertEqual(self.context, request["adopted"])
        self.assertEqual(result, self.resolve(request["includes"]))
        build.assert_not_called()
        verify.assert_called_once_with("plan")


if __name__ == "__main__":
    unittest.main()
