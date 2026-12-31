"""Run with Python 3.11+ on Win64. UECLING_TEST_WORKER enables the compiler test."""
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BinaryUsn import BinaryUsnCache
from BuildIncremental import Build, build_plan, configure_dynamic_crt, digest, read_dependencies
from GenerateHeaderModules import generate, parse_includes


class HeaderModuleTests(unittest.TestCase):
    def test_adoptable_map_owns_observed_editor_entries_without_widening_the_graph(self):
        with tempfile.TemporaryDirectory() as tmp:
            module = Path(tmp).resolve() / "Engine"
            classes = module / "Classes"
            target = dict(Name="Sample", Platform="Win64", Configuration="Development",
                          Modules={"Engine": dict(Type="CPlusPlus", Directory=str(module),
                                                  PublicIncludePaths=[str(classes)], PublicDependencyModules=[])})
            entry = classes / "Engine/Engine.h"
            world = classes / "Engine/World.h"
            inner = classes / "Engine/PrivateChoice.h"
            actor = classes / "GameFramework/Actor.h"
            for header in (entry, world, inner, actor):
                header.parent.mkdir(exist_ok=True, parents=True)
                header.write_text("#pragma once\n", encoding="utf-8")
            trace = module / "includes.log"
            nested = f". {entry}\n.. {inner}\n... {world}\n"
            trace.write_text(nested, encoding="utf-8")

            def entries(automatic=True):
                text, info = generate(target, ["Engine"], [trace], automatic=automatic)
                self.assertEqual(text.count('  header "'), len(info["entries"]["Engine"]))
                return info["entries"]["Engine"]

            self.assertEqual(list(entries(False)), [entry.as_posix()])
            self.assertEqual(list(entries()), [entry.as_posix(), world.as_posix()])
            trace.write_text(nested + f". {actor}\n. {world}\n", encoding="utf-8")
            direct = entries()
            self.assertEqual(list(direct), [entry.as_posix(), actor.as_posix(), world.as_posix()])
            self.assertEqual(direct[world.as_posix()], ["<TU>"])
            trace.write_text(nested, encoding="utf-8")
            world.write_text("// intentionally textual\n", encoding="utf-8")
            self.assertEqual(list(entries()), [entry.as_posix()])

    def test_lazy_header_sizes_are_optional_byte_counts(self):
        with tempfile.TemporaryDirectory() as tmp:
            module = Path(tmp).resolve() / "Core"
            public = module / "Public"
            public.mkdir(parents=True)
            target = dict(Name="Sample", Platform="Win64", Configuration="Development",
                          Modules={"Core": dict(Type="CPlusPlus", Directory=str(module),
                                                PublicIncludePaths=[str(public)], PublicDependencyModules=[])})
            entry = public / "Tiny.h"
            entry.write_bytes("#pragma once\r\n// \u03bb\n".encode())
            trace = module / "includes.log"
            trace.write_text(f". {entry}\n", encoding="utf-8")
            args = target, ["Core"], [trace]
            lazy, report = generate(*args)
            plain, old = generate(*args, header_sizes=False)
            attr = f" {{ size {len(entry.read_bytes())} }}"
            self.assertIn(f'header "{entry.as_posix()}"{attr}', lazy)
            self.assertEqual(lazy.replace(attr, ""), plain)
            self.assertTrue(report["header_sizes"])
            self.assertFalse(old["header_sizes"])
            self.assertEqual(report["entries"], old["entries"])
            self.assertEqual(report["declarations_sha256"], old["declarations_sha256"])
            entry.write_bytes(entry.read_bytes() + b"// new\n")
            changed, _ = generate(*args)
            self.assertNotEqual(changed, lazy)
            self.assertIn(f"{{ size {entry.stat().st_size} }}", changed)

    def test_resolve_real_relative_script_includes_without_relaxing_maps(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            nested = root / "Widgets"
            nested.mkdir()
            parent = root / "Base.h"
            parent.touch()
            trace = f".. {nested / '..' / parent.name}\n"
            self.assertEqual(list(parse_includes(trace, resolve_parents=True)), [(2, parent)])
            with self.assertRaises(ValueError):
                list(parse_includes(trace))
            with self.assertRaises(ValueError):
                list(parse_includes(". ../Unknown.h", resolve_parents=True))
            with self.assertRaises(FileNotFoundError):
                list(parse_includes(trace.replace("Base.h", "Missing.h"), resolve_parents=True))

    def test_missing_include_parent_reports_trace_and_header(self):
        with tempfile.TemporaryDirectory() as tmp:
            trace = Path(tmp) / "missing-level.log"
            trace.write_text(f".. {trace.parent / 'Orphan.h'}\n", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, r"Missing include parent.*missing-level.log.*Orphan.h"):
                generate({"Modules": {}}, [], [trace])

    def test_default_ue_reflection_entry(self):
        with tempfile.TemporaryDirectory() as tmp:
            module = Path(tmp).resolve() / "CoreUObject"
            public = module / "Public"
            headers = public / "UObject"
            headers.mkdir(parents=True)
            target = dict(Name="Sample", Platform="Win64", Configuration="Development",
                          Modules={"CoreUObject": dict(Type="CPlusPlus", Directory=str(module),
                                                     PublicIncludePaths=[str(public)], PublicDependencyModules=[])})
            obj = headers / "Object.h"
            obj.write_text("#pragma once\n")
            reflection = headers / "GeneratedCppIncludes.h"
            trace = module / "includes.log"
            trace.write_text(f". {obj}\n", encoding="utf-8")
            def render():
                return generate(target, ["CoreUObject"], [trace])

            with self.assertRaisesRegex(ValueError, "CoreUObject"):
                generate(target, [], [], with_ue_reflection=True)
            with self.assertRaisesRegex(ValueError, "Missing"):
                render()
            reflection.write_text("#pragma once\n// HEADER_UNIT_SKIP\n")
            with self.assertRaisesRegex(ValueError, "ineligible"):
                render()
            reflection.write_text("#pragma once\n")
            self.assertNotIn("GeneratedCppIncludes",
                             generate(target, ["CoreUObject"], [trace], with_ue_reflection=False)[0])
            self.assertEqual(render(), generate(target, ["CoreUObject"], [trace], with_ue_reflection=True))
            self.assertIn(reflection.as_posix(), render()[0])
            managed = [headers / name for name in ("GarbageCollection.h", "Reload.h",
                                                    "PropertyAccessUtil.h", "UObjectHash.h")]
            for path in managed:
                path.write_text("#pragma once\n")
            mapping = render()[0]
            for path in managed:
                self.assertEqual(mapping.count(path.as_posix()), 1)
                self.assertNotIn(path.as_posix(), generate(target, ["CoreUObject"], [trace],
                                                            with_ue_reflection=False)[0])
            trace.write_text(f". {obj}\n. {reflection}\n", encoding="utf-8")
            mapping, report = render()
            self.assertEqual(mapping.count("GeneratedCppIncludes.h"), 1)
            self.assertEqual(set(report["entries"]["CoreUObject"][reflection.as_posix()]),
                             {"<TU>", "<UE reflection>"})

    def test_reflection_owns_object_through_a_private_module_dependency(self):
        # EditorSubsystem exposes an Engine base in its public header, yet all
        # three dependencies are private in its UE 5.9 Build.cs.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            core = root / "CoreUObject" / "Public"
            editor = root / "EditorSubsystem" / "Public"
            types = core / "UObject"
            types.mkdir(parents=True)
            editor.mkdir(parents=True)
            macros = types / "ObjectMacros.h"
            obj = types / "Object.h"
            sub = editor / "EditorSubsystem.h"
            bridge = root / "Engine" / "Public" / "Subsystems" / "Subsystem.h"
            bridge.parent.mkdir(parents=True)
            for path in (macros, obj, sub, bridge, types / "GeneratedCppIncludes.h"):
                path.write_text("#pragma once\n")
            modules = {p.parent.name: dict(Type="CPlusPlus", Directory=str(p.parent),
                                            PublicIncludePaths=[str(p)], PublicDependencyModules=[])
                       for p in (core, editor)}
            target = dict(Name="Sample", Platform="Win64", Configuration="Development", Modules=modules)
            trace = root / "includes.log"
            trace.write_text(f". {macros}\n. {sub}\n.. {bridge}\n... {obj}\n", encoding="utf-8")
            mapping, report = generate(target, list(modules), [trace], transitive=True, automatic=True)
            self.assertEqual(mapping.count(obj.as_posix()), 1)
            self.assertIn(obj.as_posix(), report["entries"]["CoreUObject"])
            self.assertEqual(report["public_dependencies"]["EditorSubsystem"], [])
            self.assertNotIn(bridge.as_posix(), mapping)
            plain, _ = generate(target, list(modules), [trace], automatic=True, with_ue_reflection=False)
            self.assertNotIn(obj.as_posix(), plain)

    def test_dependency_inventory_matches_resolved_paths(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            inc = root / "include files"
            inc.mkdir()
            header = inc / "Types.h"
            header.touch()
            sibling = root / "Elsewhere.h"
            sibling.touch()
            plan = dict(version=1, worker="unused.exe", cache="cache")
            build = Build(root / "plan.json", plan, None, print)
            build.inventory(inc)
            self.assertEqual(build.regular_files, {str(header)})
            deps = root / "sample.d"
            deps.write_text(f'UEClingDependencies: "{header}" "include files/../Elsewhere.h"\n',
                            encoding="utf-8")
            expected = read_dependencies(deps, root)
            self.assertEqual(expected, {header, sibling})
            self.assertEqual(read_dependencies(deps, root, build.regular_files), expected)

    def test_usn_fallback_when_volume_unavailable(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "sample.lib"
            path.write_bytes(b"0123")
            cache = BinaryUsnCache(Path(tmp) / "cache.json")
            with patch("BinaryUsn.stamp", side_effect=PermissionError("volume unavailable")):
                self.assertEqual(cache.digest(path, digest), digest(path))
            self.assertEqual((cache.hits, cache.fallbacks, cache.current), (0, 1, {}))

    def test_binary_same_time_edit_and_replace(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "sample.lib"
            index = path.with_suffix(".json")
            path.write_bytes(b"0123")
            original = path.stat()

            def validate(expected_hits):
                cache = BinaryUsnCache(index)
                self.assertEqual(cache.digest(path, digest), digest(path))
                if cache.fallbacks:
                    self.skipTest("Local NTFS journal unavailable")
                self.assertEqual(cache.hits, expected_hits)
                index.write_text(json.dumps(cache.current))

            validate(0)
            validate(1)
            path.write_bytes(b"4567")
            os.utime(path, ns=(original.st_atime_ns, original.st_mtime_ns))
            validate(0)
            replacement = path.with_suffix(".tmp")
            replacement.write_bytes(b"4567")
            os.utime(replacement, ns=(original.st_atime_ns, original.st_mtime_ns))
            replacement.replace(path)
            validate(0)
            validate(1)
            saved = json.loads(index.read_text())
            saved[str(path)][0][1] += 1  # Simulate a change of journal ID.
            index.write_text(json.dumps(saved))
            validate(0)

    def test_public_crossings_and_textual_headers(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            modules = {}
            for name, deps in [("Core", []), ("Game", ["Core"])]:
                public = root / name / "Public"
                public.mkdir(parents=True)
                modules[name] = dict(Type="CPlusPlus", Directory=str(public.parent),
                                     PublicDependencyModules=deps, PublicIncludePaths=[str(public)])
            target = dict(Name="Sample", Platform="Win64", Configuration="Development", Modules=modules)
            core = root / "Core/Public"
            game = root / "Game/Public/Game.h"
            trace = root / "includes.log"
            headers = [game, core / "Types.h", core / "Types.h", core / "Body.inl",
                       core / "HideWindowsPlatformTypes.h", core / "Skip.h", core / "Repeated.h"]
            for path in headers:
                path.write_text("#pragma once\n")
            headers[-1].write_text("#define X 1\n")
            headers[-2].write_text("#pragma once\n// HEADER_UNIT_SKIP\n")
            trace.write_text(f". {game}\n.. {root / 'Game.generated.h'}\n"
                             + "".join(f"... {p}\n" for p in headers[1:]), encoding="utf-8")
            result, info = generate(target, ["Core", "Game"], [trace])
            self.assertIn("use UECore\n", result)
            self.assertEqual(result.count("Types.h"), 1)
            self.assertEqual(len(info["entries"]["Core"]), 1)
            self.assertEqual(len(info["textual"]), 4)
            self.assertEqual(generate(target, ["Core", "Game"], [trace, trace])[0], result)

    def test_crt_opt_in_and_conflicts(self):
        config = {"vc_lib_dir": "vc", "ucrt_lib_dir": "sdk"}
        plan = dict(objects=[dict(id="a")], pch_layers=[dict(id="b")], links=[dict(id="c")])
        configure_dynamic_crt(plan)
        self.assertNotIn("arguments", plan["objects"][0])
        configure_dynamic_crt(dict(plan, win64_dynamic_crt=config))
        for node in plan["objects"] + plan["pch_layers"]:
            self.assertEqual(node["arguments"], ["-fms-runtime-lib=dll"])
        self.assertEqual([Path(p).name for p in plan["links"][0]["libraries"]],
                         ["msvcprt.lib", "msvcrt.lib", "vcruntime.lib", "ucrt.lib"])
        for lib in ["libcmt.lib", "LibCpMT.lib", "libvcruntime.lib", "libucrtd.lib"]:
            with self.assertRaises(ValueError):
                configure_dynamic_crt(dict(win64_dynamic_crt=config, links=[dict(libraries=[lib])]))
        for option in ["-fms-runtime-lib=static", "-U_DLL", "-D_DEBUG=1", "/MT"]:
            with self.assertRaises(ValueError):
                configure_dynamic_crt(dict(win64_dynamic_crt=config, objects=[dict(id="a", arguments=[option])]))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER to the Win64 Worker")
    def test_ms_member_pointer_with_registration_header(self):
        # A second declaration after a PCM import can lack MSInheritanceAttr.
        # Exercise the actual ABI name mangler without depending on a UE SDK.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            core = root / "Core" / "Public"
            types = root / "CoreUObject" / "Public"
            api = types / "UObject"
            core.mkdir(parents=True)
            api.mkdir(parents=True)
            modules = {p.parent.name: dict(Type="CPlusPlus", Directory=str(p.parent),
                                           PublicIncludePaths=[str(p)], PublicDependencyModules=deps)
                       for p, deps in [(core, []), (types, ["Core"])]}
            target = dict(Name="Sample", Platform="Win64", Configuration="Development", Modules=modules)
            (core / "Forward.h").write_text("#pragma once\nclass Node;\n")
            (api / "Object.h").write_text(
                '#pragma once\n#include "Forward.h"\n'
                'template<class T, T* T::*Next> struct Walker { T* step(T* p) { return p->*Next; } };\n'
                'class Node { Node *next; public: using Iter = Walker<Node, &Node::next>; };\n')
            (api / "GeneratedCppIncludes.h").write_text('#pragma once\n#include "Object.h"\nclass Node;\n')
            trace = root / "includes.log"
            trace.write_text(f". {api / 'Object.h'}\n.. {core / 'Forward.h'}\n", encoding="utf-8")
            mapping = root / "module.modulemap"
            mapping.write_text(generate(target, list(modules), [trace])[0],
                               encoding="utf-8")
            script = root / "Script"
            script.mkdir()
            (script / "Registration.cpp").write_text(
                '#include "UObject/GeneratedCppIncludes.h"\n'
                'Node* next(Node::Iter &w, Node* p) { return w.step(p); }\n')
            obj = dict(id="Registration", source="Registration.cpp", header_module_map=str(mapping),
                       include_dirs=[str(core), str(types)], arguments=["-std=c++20", "-gcodeview", "-g2"])
            plan = root / "plan.json"
            plan.write_text(json.dumps(dict(version=1, directory=str(script), cache=str(root / "cache"),
                                            worker=os.environ["UECLING_TEST_WORKER"], objects=[obj])))
            result = build_plan(plan, None, None, print)
            self.assertTrue(Path(result["objects"]["Registration"]).is_file())
            self.assertEqual(len(list((root / "cache").rglob("*.pcm"))), 2)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER to the Win64 Worker")
    def test_offline_edits(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "Script files"
            source.mkdir()
            native = root / "Native"
            native.mkdir()
            mapping = native / "module.modulemap"
            mapping.write_text('module SampleA { header "Native.h" export * }\n')
            header = native / "Native.h"
            leaf = native / "Leaf.h"
            header.write_text('#pragma once\n#include "Leaf.h"\n')
            leaf.write_text("#pragma once\nconstexpr int NativeValue = 1;\n")
            script = source / "Script.h"
            script.write_text("constexpr int ScriptValue = 1;\n")
            main = source / "A.cpp"
            main.write_text('#include "Native.h"\n#include "Script.h"\n'
                            'int value() {return NativeValue + ScriptValue;}\n')
            (source / "B.cpp").write_text('#include "Native.h"\nint other() {return NativeValue;}\n')
            profile = dict(version=1, directory=str(source), cache=str(root / "cache"),
                           worker=os.environ["UECLING_TEST_WORKER"],
                           objects=[dict(id=name, source=name + ".cpp", include_dirs=[str(native)],
                                         arguments=["-std=c++20"], header_module_map=str(mapping))
                                    for name in ("A", "B")])
            plan = root / "plan.json"
            plan.write_text(json.dumps(profile))
            def compile_objects():
                result = build_plan(plan, None, None, print)
                return result["objects"], {p: p.stat().st_mtime_ns for p in root.rglob("*.pcm")}
            def edit(path, before, after):
                original = path.stat()
                data = path.read_bytes()
                self.assertIn(before, data)
                path.write_bytes(data.replace(before, after))
                os.utime(path, ns=(original.st_atime_ns, original.st_mtime_ns))
                self.assertEqual(path.stat().st_size, original.st_size)
                self.assertEqual(path.stat().st_mtime_ns, original.st_mtime_ns)

            first, old_pcm = compile_objects()
            self.assertEqual(len(old_pcm), 1)
            self.assertEqual((first, old_pcm), compile_objects())
            edit(script, b"= 1", b"= 2")
            second, same_pcm = compile_objects()
            self.assertNotEqual(first["A"], second["A"])
            self.assertEqual(first["B"], second["B"])
            self.assertEqual(old_pcm, same_pcm)
            edit(leaf, b"= 1", b"= 3")
            third, new_pcm = compile_objects()
            self.assertTrue(all(third[k] != second[k] for k in second))
            self.assertEqual(len(new_pcm), 2)
            edit(mapping, b"SampleA", b"SampleB")
            fourth, new_map = compile_objects()
            self.assertTrue(all(fourth[k] != third[k] for k in third))
            self.assertEqual(len(new_map), 3)
            good = main.read_bytes()
            main.write_bytes(good + b"static_assert(false);\n")
            with self.assertRaisesRegex(ValueError, "Worker exited"):
                compile_objects()
            main.write_bytes(good)
            self.assertEqual((fourth, new_map), compile_objects())
            main.write_bytes(good + b"static_assert(NativeValue == 3 && ScriptValue == 2);\n")
            self.assertEqual(compile_objects()[1], new_map)


if __name__ == "__main__":
    unittest.main()
