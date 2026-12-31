"""Typed profile discovery, edit compatibility and failure recovery without an Editor."""
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import (affected_actions, build_plan, configure_ue_layout, locked_cache, read_dependencies,
                              ue_layout_options, ue_packing_option, write_response)
from BuildTypedScripts import TypedBuild, build_candidate, build_compatibility, database_flags, script_includes
from CreateTypedProfile import discover_package, discover_sources, sdk_paths, shared_defines
from GenerateTypedReflection import cpp_prelude
from ResolveUeModules import has_untracked_search, prepare_header_modules


class TypedModulesTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.header = self.root / "Types.h"
        self.header.write_text('#pragma once\n#include "Types.generated.h"\n')
        self.source = self.root / "Types.cpp"
        self.source.write_text('#include "Types.h"\n')
        self.plan = self.root / "plan.json"
        self.data = dict(version=1, cache="cache", worker="unused.exe",
                         objects=[dict(id="Types", source="Types.cpp")],
                         typed_headers=[dict(id="reg", header="Types.h", module="Scripts", objects=["Types"])],
                         links=[dict(id="Scripts", objects=["Types", "reg"])])
        self.plan.write_text(json.dumps(self.data))

    def test_only_indexed_script_iquote_is_tracked(self):
        build = TypedBuild(self.plan, self.data)
        scripts = self.root / "Scripts"
        flags = ["-iquote", str(scripts)]
        self.assertEqual(build.script_quote_roots(flags), [])
        self.assertTrue(has_untracked_search(dict(arguments=flags)))
        build.publish_headers(self.data["typed_headers"][0], [(self.header, "// current\n")])
        build.script_header_root = build.generated_include
        roots = build.script_quote_roots(flags)
        self.assertEqual(roots, [scripts])
        self.assertFalse(has_untracked_search(dict(arguments=flags), quote_roots=roots))
        for extra in (["-iquote", str(scripts / "Other")], ["-iquote"], ["-iquoteOther"]):
            self.assertTrue(has_untracked_search(dict(arguments=flags + extra), quote_roots=roots))

    def test_reflection_and_object_use_the_same_quoted_search_projection(self):
        scripts = self.root / "Scripts"
        native = self.root / "Native"
        generated = self.root / "Generated"
        for folder in (scripts, native, generated):
            folder.mkdir()
        mapping = native / "module.modulemap"
        mapping.write_text('module UECore { header "Core.h" export * }\n')
        (native / "Core.h").touch()
        build = TypedBuild(self.plan, self.data)
        build.cache.mkdir()
        for tool in build.global_inputs:
            tool.touch()
        build.script_header_root = generated
        build.native_module_sets[mapping] = ("UECore",)
        node = dict(header_module_map=str(mapping), include_dirs=[str(generated), str(native)],
                    arguments=["-std=c++20", "-iquote", scripts.as_posix()])

        # Stop before invoking Clang. Examine both the original reflection
        # inputs and the private native TU passed to the module writer.
        class StopAtWriter(Exception):
            pass

        with patch.object(build, "consumer_modules", wraps=build.consumer_modules) as consumer, \
                patch.object(build, "header_modules", side_effect=StopAtWriter) as writer:
            with self.assertRaises(StopAtWriter):
                build.generate(self.data["typed_headers"][0], node, None, preview=self.header)
        _, key, flags = consumer.call_args.args
        self.assertIn(str(scripts), key["inventory"])
        self.assertIn(scripts.as_posix(), flags)
        self.assertIn(generated.as_posix(), flags)
        _, native_key, options = writer.call_args.args
        self.assertEqual(native_key["arguments"], ["-std=c++20"])
        self.assertNotIn("-iquote", options)
        self.assertNotIn(generated.as_posix(), options)
        self.assertIn(native.as_posix(), options)

    def test_package_discovery_and_ambiguity(self):
        helper = self.root / "A.cpp"
        helper.touch()
        (self.root / "Types.generated.cpp").touch()
        self.assertEqual(discover_sources(self.root), (self.header, [self.source, helper]))
        (self.root / "Other.h").write_text('# include "Other.generated.h"\n')
        with self.assertRaisesRegex(ValueError, "found 2"):
            discover_sources(self.root)

    def test_actor_with_unreflected_helpers(self):
        files = self.root / "Scripts"
        files.mkdir()
        (files / "Ledger.h").write_text("class FLedger {};\n")
        (files / "Ledger.cpp").write_text('#include "Ledger.h"\n')
        (files / "Rules.hpp").write_text("#pragma once\n")
        (files / "Rules.inl").write_text("#pragma once\n")
        (files / "Rules.cpp").write_text('#include "Rules.hpp"\n#include "Rules.inl"\n')
        with self.assertRaisesRegex(ValueError, "found 0"):
            discover_package(files)
        actor = files / "Board.h"
        actor.write_text('#include "Board.generated.h"\nUCLASS() class ABoard : public AActor {};')
        actor.with_suffix(".cpp").write_text('#include "Board.h"\n')
        self.assertEqual(discover_package(files),
                         (actor, [files / "Board.cpp", files / "Ledger.cpp", files / "Rules.cpp"], []))

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER for Win64")
    def test_template_definition_rebuilds_only_its_consumers(self):
        scripts = self.root / "Scripts"
        scripts.mkdir()
        public = scripts / "Rules.hpp"
        body = scripts / "Rules.inl"
        impl = scripts / "Rules.cpp"
        declaration = "#pragma once\ntemplate<class T> T Scale(T);\nextern template int Scale<int>(int);\n"
        include = '#include "Rules.inl"\n'
        instance = "template int Scale<int>(int);\n"
        for name in ("A", "B"):
            (scripts / (name + ".cpp")).write_text(
                '#include "Rules.hpp"\n' + f"int {name}(int N) {{ return Scale(N); }}\n")
        self.plan.write_text(json.dumps(dict(version=1, directory="Scripts", cache="../cache",
            worker=os.environ["UECLING_TEST_WORKER"],
            objects=[dict(id=s, source=s + ".cpp", arguments=["-std=c++20"]) for s in ("A", "B", "Rules")])))

        def compile_files():
            log = []
            build_plan(self.plan, None, None, log.append)
            return {line.removeprefix("built obj-") for line in log if line.startswith("built obj-")}

        for shared in (False, True):
            with self.subTest(shared=shared):
                public.write_text(declaration + (include if shared else ""))
                impl.write_text('#include "Rules.hpp"\n' + ("" if shared else include) + instance)
                body.write_text("template<class T> T Scale(T N) { return N * 2; }\n")
                self.assertEqual(compile_files(), {"A", "B", "Rules"})
                self.assertEqual(compile_files(), set())
                body.write_text("template<class T> T Scale(T N) { return N * 3; }\n")
                self.assertEqual(compile_files(), {"A", "B", "Rules"} if shared else {"Rules"})

    def test_class_owner_and_additional_headers(self):
        self.assertEqual(discover_package(self.root), (self.header, [self.source], []))
        other = self.root / "Common.h"
        other.write_text('#include "Common.generated.h"\nUSTRUCT() struct FCommon {};')
        nested = self.root / "Widgets"
        nested.mkdir()
        child = nested / "Board.h"
        child.write_text('#include "Board.generated.h"\nUCLASS() class UBoard {};')
        child.with_suffix(".cpp").touch()
        self.header.write_text('#include "Types.generated.h"\nUCLASS() class UTypes {};')
        self.assertEqual(discover_package(self.root),
                         (self.header, [self.source, child.with_suffix(".cpp")], [other, child]))
        (nested / other.name).write_text(other.read_text())
        with self.assertRaisesRegex(ValueError, "unique"):
            discover_package(self.root)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER to the Win64 Worker")
    def test_native_modules_survive_script_type_add_remove_and_quotes(self):
        native = self.root / "Native"
        script = self.root / "Scripts"
        native.mkdir()
        script.mkdir()
        mapping = native / "module.modulemap"
        mapping.write_text('module UECore { header "Stable.h" export * }\n')
        header = native / "Stable.h"
        header.write_text('#pragma once\nconstexpr int value = 1;\n')
        self.data["worker"] = os.environ["UECLING_TEST_WORKER"]
        source = script / "Main.cpp"
        source.write_text('#include "Stable.h"\n#include "Types.generated.h"\n'
                          '#if __has_include("Extra.generated.h")\n#include "Extra.generated.h"\n#endif\n'
                          'int run() { return value + SCRIPT; }\n')

        def compile_one(extra, owner=None, define=None):
            build = TypedBuild(self.plan, self.data)
            inputs = [(self.header, "#define SCRIPT 3\n")]
            if extra:
                inputs.append((self.root / "Extra.h", "#undef SCRIPT\n#define SCRIPT 4\n"))
            build.publish_headers(self.data["typed_headers"][0], inputs)
            build.script_header_root = build.generated_include
            build.native_module_sets[mapping] = ("UECore",)
            build.script_owner_root = owner
            node = dict(id="Main", source=str(source), header_module_map=str(mapping),
                        include_dirs=[str(build.generated_include), str(native)],
                        arguments=["-std=c++20", "-iquote", script.as_posix()])
            if owner:
                node["include_dirs"].insert(1, str(owner))
            if define:
                node["arguments"].append(define)
            obj = build.compile(node, None, "obj")
            context = json.loads(build.file_contexts["Main"].read_text())
            if owner:
                self.assertIn(owner.as_posix(), context["arguments"])
            self.assertEqual(len(context["pcm"]), 1)
            self.assertIn("-fno-implicit-modules", context["arguments"])
            return obj, Path(context["pcm"][0])

        first, pcm = compile_one(False)
        previous = pcm.stat()
        second, again = compile_one(True)
        self.assertNotEqual(first, second)
        self.assertEqual(pcm, again)
        self.assertEqual(previous.st_mtime_ns, again.stat().st_mtime_ns)
        third, after = compile_one(False)
        self.assertEqual(pcm, after)
        self.assertNotEqual(second, third)
        owner = script / "Probe"
        owner.mkdir()
        fourth, same = compile_one(False, owner)
        self.assertNotEqual(third, fourth)
        self.assertEqual(pcm, same)
        self.assertEqual(previous.st_mtime_ns, same.stat().st_mtime_ns)
        _, different = compile_one(False, owner, "-DUE_NATIVE_MODE=1")
        self.assertNotEqual(pcm, different)
        # Keep every native input check, even with restored size and time.
        original = header.stat()
        header.write_text('#pragma once\nconstexpr int value = 2;\n')
        os.utime(header, ns=(original.st_atime_ns, original.st_mtime_ns))
        _, replaced = compile_one(False)
        self.assertNotEqual(pcm, replaced)

    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER to the Win64 Worker")
    def test_native_probe_preserves_positive_has_include_and_script_shadowing(self):
        native, scripts = self.root / "Public", self.root / "Scripts"
        native.mkdir()
        scripts.mkdir()
        owner = scripts / "Probe"
        owner.mkdir()
        header = native / "Probe.h"
        header.write_text('#pragma once\n#if __has_include("Overlay.generated.h")\n'
                          'constexpr int Mode = 1;\n#elif __has_include("Extra.h")\n'
                          '#include "Extra.h"\n#else\nconstexpr int Mode = 0;\n#endif\n')
        mapping = f'module UECore {{ header "{header.as_posix()}" export * }}\n'
        owners = {"entries": {"Core": {header.as_posix(): []}},
                  "header_sizes": False, "declarations_sha256": hashlib.sha256(mapping.encode()).hexdigest()}
        index = SimpleNamespace(target={"Modules": {}}, pcm_candidates=lambda trace: ["Core"])
        self.data["worker"] = os.environ["UECLING_TEST_WORKER"]
        self.data["win64_ue_modules"] = dict(ubt=str(self.plan), uht=str(self.plan))

        def check(expected):
            self.source.write_text(f'#include "Probe.h"\nstatic_assert(Mode == {expected});\n')
            build = TypedBuild(self.plan, self.data)
            inputs = [(self.header, "// current\n")]
            if expected == 1:
                inputs.append((self.root / "Overlay.h", "// optional\n"))
            build.publish_headers(self.data["typed_headers"][0], inputs)
            build.script_header_root = build.generated_include
            build.script_owner_root = owner
            plan = dict(self.data, objects=[dict(id="Types", source=str(self.source),
                        include_dirs=[str(build.generated_include), str(owner), str(native)],
                        arguments=["-std=c++20", "-iquote", scripts.as_posix()])])
            summary = {"Types": dict(matches=[dict(header=str(header))], modules=["Core"])}
            with patch("ResolveUeModules.generate", return_value=(mapping, dict(owners))):
                prepare_header_modules(build, plan, index, summary, write_response, read_dependencies)
            node = plan["objects"][0]
            self.assertEqual(bool(build.native_module_sets[Path(node["header_module_map"])]), expected == 0)
            self.assertTrue(build.compile(node, None, "obj").is_file())

        check(0)
        check(1)
        check(0)
        (scripts / "Extra.h").write_text('constexpr int Mode = 2;\n')
        check(2)
        (scripts / "Extra.h").unlink()
        check(0)
        (owner / "Extra.h").write_text('constexpr int Mode = 3;\n')
        check(3)
        (owner / "Extra.h").unlink()
        check(0)

    def test_generated_set_removal_cannot_leak_stale_includes(self):
        build = TypedBuild(self.plan, self.data)
        declaration = self.data["typed_headers"][0]
        other = self.root / "B.h"
        first = build.publish_headers(declaration, [(self.header, "current"), (other, "secondary")])
        second = build.publish_headers(declaration, [(self.header, "edited"), (other, "secondary")])
        self.assertEqual(first, second)
        self.assertEqual(second.read_text(), "edited")
        self.assertTrue((first.parent / "B.generated.h").exists())
        single = build.publish_header(declaration, self.header, "new")
        self.assertNotEqual(first.parent, single.parent)
        self.assertFalse((single.parent / "B.generated.h").exists())

    def test_managed_local_includes_stay_out_of_native_search(self):
        build = TypedBuild(self.plan, self.data)
        build.generated_include = self.root / "generated"
        generated = str(build.generated_include)
        owner = self.data["objects"][0]
        self.assertEqual(script_includes(build, owner, self.header, managed_profile=True), [generated])
        conventional = [generated, str(self.root)]
        self.assertEqual(script_includes(build, owner, self.header, managed_profile=False), conventional)
        for node in (dict(source="sub/Helper.cpp"), dict(source="Types.cpp", include_dirs=[str(self.root)])):
            self.assertEqual(script_includes(build, node, self.header, managed_profile=True), conventional)
        from CreateTypedProfile import header_unit
        unit, contents = header_unit(build.directory, "ExampleScripts", self.header)
        unit.parent.mkdir(parents=True)
        unit.write_bytes(contents)
        node = dict(source=str(unit))
        self.assertEqual(script_includes(build, node, self.header, managed_profile=True), [generated])
        self.assertEqual(script_includes(build, node, self.header, managed_profile=False), conventional)
        explicit = dict(node, include_dirs=[str(self.root)])
        self.assertEqual(script_includes(build, explicit, self.header, managed_profile=True), conventional)
        unit.write_bytes(contents + b'#include "Extra.h"\n')
        self.assertEqual(script_includes(build, node, self.header, managed_profile=True), conventional)

    def test_managed_registration_includes_the_declaring_file_directly(self):
        path = self.root / "script files" / "Types.h"
        self.assertIn(f'#include "{path.as_posix()}"', cpp_prelude(path, True, False, False))
        self.assertIn('#include "Types.h"', cpp_prelude(path, False, False, False))

    def test_ubt_settings_avoid_inventing_module_imports(self):
        header = self.root / "Shared.h"
        header.write_text('#pragma once\n#define UE_APP_NAME "UnrealEditor"\n#define UE_VALIDATE_INTERNAL_API 0\n'
                          '#define UMG_API DLLIMPORT\n#define CORE_API DLLIMPORT\n')
        args = shared_defines(header, ["Core"])
        self.assertIn('-DUE_APP_NAME="UnrealEditor"', args)
        self.assertIn("-DUE_VALIDATE_INTERNAL_API=0", args)
        self.assertNotIn("-DUMG_API=DLLIMPORT", args)
        self.assertEqual(args.count("-DCORE_API=DLLIMPORT"), 1)
        header.write_text("#if UE_EDITOR\n#define FLAG 1\n#endif\n")
        with self.assertRaisesRegex(ValueError, "Unsupported shared definition"):
            shared_defines(header, [])

    def test_ubt_packing_options(self):
        self.assertEqual(ue_packing_option("/Zp\n-Zp1\n"), "-fpack-struct=1")
        for n in (1, 2, 4, 8, 16):
            self.assertEqual(ue_packing_option(f' /MD\n "/Zp{n}"\r\n'), f"-fpack-struct={n}")
        self.assertIsNone(ue_packing_option('/MD\n/DZp8\n/I "C:/Zp8"\n'))
        for problem in ("/Zp3", "/Zp8\n/Zp4", "/Zp16other"):
            with self.assertRaisesRegex(ValueError, "member packing"):
                ue_packing_option(problem)

    def test_ubt_aligned_storage_is_explicit_and_excludes_private_definitions(self):
        disabled = "_DISABLE_EXTENDED_ALIGNED_STORAGE"
        enabled = "_ENABLE_EXTENDED_ALIGNED_STORAGE"
        self.assertEqual(ue_layout_options("/D_MY_PRIVATE=1\n/DMODULE_API=DLLEXPORT\n"), ())
        self.assertEqual(ue_layout_options(f'/Zp8\n/D "{disabled}=1"\n/D{disabled}\n'),
                         ("-fpack-struct=8", f"-D{disabled}=1"))
        self.assertEqual(ue_layout_options(f"-D{enabled}"), (f"-D{enabled}=1",))
        with self.assertRaisesRegex(ValueError, "aligned storage"):
            ue_layout_options(f"/D{disabled}\n/D{enabled}")
        rsp = self.root / "Game.Shared.rsp"
        rsp.write_text(f"/D{disabled}\n")
        self.data.update(win64_ue_modules={}, target_inputs={rsp.name: "x"})
        build = TypedBuild(self.plan, self.data)
        node, = self.data["objects"]
        for args in ([], [f"-D{disabled}"], ["-D", f"{disabled}=1"]):
            node["arguments"] = args.copy()
            configure_ue_layout(build, self.data)
            configure_ue_layout(build, self.data)
            self.assertEqual(node["arguments"], args or [f"-D{disabled}=1"])
        for args in ([f"-D{enabled}=1"], ["-U", disabled], [f"-U{disabled}"]):
            node["arguments"] = args
            with self.assertRaisesRegex(ValueError, "aligned storage"):
                configure_ue_layout(build, self.data)

    def test_existing_profile_uses_target_packing_once_and_rejects_a_conflict(self):
        rsp = self.root / "Game.Shared.rsp"
        rsp.write_text("/Zp8\n", encoding="utf-8-sig")
        build = TypedBuild(self.plan, self.data)
        node, = self.data["objects"]
        self.data["inputs"] = [rsp.name]
        configure_ue_layout(build, self.data)
        self.assertNotIn("arguments", node)
        self.data.update(win64_ue_modules=dict(ubt="target.json", uht="uht.json"), pch_layers=[dict(id="p")])
        configure_ue_layout(build, self.data)
        configure_ue_layout(build, self.data)
        for record in (node, self.data["pch_layers"][0]):
            self.assertEqual(record["arguments"], ["-fpack-struct=8"])
            self.assertEqual(database_flags(record["arguments"])[0], record["arguments"])
        for arg in ("-fpack-struct=16", "-fpack-struct", "-fno-pack-struct", "/Zp4"):
            node["arguments"] = [arg]
            with self.assertRaisesRegex(ValueError, "member packing"):
                configure_ue_layout(build, self.data)
        other = self.root / "Other.Shared.rsp"
        other.write_text("/Zp4\n")
        self.data["inputs"].append(other.name)
        with self.assertRaisesRegex(ValueError, "disagree"):
            configure_ue_layout(build, self.data)

    def test_sdk_uses_the_exported_versions(self):
        rsp = self.root / "target.rsp"
        paths = [self.root / "MSVC/14.44/include", self.root / "SDK/include/10.0/ucrt"]
        rsp.write_text("".join(f'/external:I "{p}"\n' for p in paths))
        dirs, crt, kernel = sdk_paths(rsp)
        self.assertEqual(dirs[:2], paths)
        self.assertEqual(Path(crt["vc_lib_dir"]), self.root / "MSVC/14.44/lib/x64")
        self.assertEqual(kernel, self.root / "SDK/Lib/10.0/um/x64/kernel32.lib")

    def test_stale_target_stops_before_launch(self):
        self.data["target_inputs"] = {str(self.header): "0" * 64}
        build = TypedBuild(self.plan, self.data)
        with self.assertRaisesRegex(ValueError, "Regenerate"):
            build_candidate(build, self.data, self.plan, {})
        self.assertFalse(build.graph_path.exists())

    def compatibility(self, *, managed=True, extra=False, folder="one", pcm="Core", map_text="module Core",
                      header_key="class", glue_key="fields", extra_arg=None, dependency="stable",
                      owner_sees_template=False, template="v1", omit_header=False, target="a", additive=None,
                      declarations=None):
        plan = json.loads(self.plan.read_text())
        plan["target_inputs"] = {"target": target}
        if extra:
            plan["objects"].append(dict(id="Util", source="sub/Util.cpp"))
            plan["links"][0]["objects"].insert(1, "Util")
            plan["source_roots"] = [".", "sub"]
        build = TypedBuild(self.plan, plan)

        def emit(name, text):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
            return str(path)

        native_map = emit(f"cache/native-map-{folder}/module.modulemap", map_text)
        if declarations is not None:
            build.generated_map_declarations[native_map] = declarations
        module = emit(f"cache/pcm/{folder}/{pcm}-TMP.pcm", folder)
        library_header = emit("Base.h", dependency)
        private = emit("Template.h", template)
        interface = emit("cache/generated/Types.generated.h", "generated header")
        source = emit(f"cache/generate-reg/{folder}/Types.generated.cpp", "generated code")
        public = [str(self.header), native_map, module, library_header]
        if owner_sees_template:
            public.append(private)
        build.actions["generate-reg"] = dict(inputs=public, outputs=dict(source=source, header=interface))
        build.actions["obj-reg"] = dict(inputs=[] if omit_header else public+[source, interface], outputs={})
        build.actions["obj-Types"] = dict(inputs=[str(self.source), private], outputs={})
        if extra:
            build.actions["obj-Util"] = dict(inputs=[emit("sub/Util.cpp", "implementation"), private], outputs={})
        owner = dict(plan["objects"][0], header_module_map=native_map, arguments=[extra_arg] if extra_arg else [])
        metadata = dict(compatibility_header_sha256=header_key, glue_abi_sha256=glue_key,
                        additive_base_header_sha256=additive, fields=[])
        return build_compatibility(build, plan, plan["objects"], self.header, {"header": Path(interface)},
                                   metadata, managed_owner=owner if managed else None)

    def test_automatic_body_only_dependencies_do_not_require_reinstance(self):
        first = self.compatibility()
        self.assertEqual(first, self.compatibility(extra=True, folder="two", template="v2"))
        self.assertNotEqual(self.compatibility(managed=False), self.compatibility(managed=False, extra=True))
        self.assertNotEqual(self.compatibility(managed=False), self.compatibility(managed=False, template="v2"))
        self.assertIsNotNone(self.compatibility(additive="base")[1])
        self.assertIsNone(self.compatibility(extra=True, additive="base")[1])

    def test_generated_header_lookup_hints_do_not_change_registered_types(self):
        before = self.compatibility(declarations="core")
        hints = dict(map_text='module Core { header "A.h" { size 42 } }', folder="two")
        self.assertEqual(before, self.compatibility(declarations="core", **hints))
        self.assertNotEqual(before, self.compatibility(declarations="other", **hints))
        self.assertNotEqual(before, self.compatibility(declarations="core", dependency="modified", **hints))
        self.assertNotEqual(self.compatibility(), self.compatibility(**hints))

    def test_registration_still_guards_layout_target_modules_and_clang_options(self):
        first = self.compatibility()
        for change in (dict(pcm="Other"), dict(map_text="module Other"), dict(header_key="layout"),
                       dict(glue_key="changed"), dict(extra_arg="-DNEW"), dict(dependency="modified"),
                       dict(target="b")):
            with self.subTest(change=change):
                self.assertNotEqual(first, self.compatibility(**change))
        self.assertNotEqual(self.compatibility(owner_sees_template=True),
                            self.compatibility(owner_sees_template=True, template="v2"))
        with self.assertRaisesRegex(ValueError, "Missing class declaration"):
            self.compatibility(omit_header=True)

    def test_failed_candidate_preserves_successful_graph(self):
        def emit(root):
            path = root / "example.obj"
            path.write_bytes(b"example")
            return {"obj": path}, {self.source}

        def fail(root):
            raise ValueError("compile failed")

        for editing in (False, True):
            build = TypedBuild(self.plan, self.data)
            with locked_cache(build.cache):
                build.action("include-scan-Types", "scan", emit)
                build.action("obj-Types", "object", emit, source=self.source)
                self.assertEqual(build.built_actions, [] if editing else ["obj-Types"])
                build.save_graph()
        graph = build.load_graph()
        self.assertEqual(set(affected_actions(graph, [self.source])["actions"]), {"obj-Types"})
        self.source.write_text("invalid")
        build = TypedBuild(self.plan, self.data)
        with locked_cache(build.cache), self.assertRaisesRegex(ValueError, "compile failed"):
            build.action("obj-Types", "object", fail, source=self.source)
        self.assertEqual(build.load_graph(), graph)

    def test_ide_does_not_require_the_worker_pcm_cache(self):
        self.assertEqual(database_flags(["-std=c++20", "-gmodules", "-MD", "-MF", "file.d"]),
                         (["-std=c++20"], False))
