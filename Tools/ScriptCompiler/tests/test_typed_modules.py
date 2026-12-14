"""Typed profile discovery, edit compatibility and failure recovery without an Editor."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import affected_actions, locked_cache
from BuildTypedScripts import TypedBuild, build_candidate, build_compatibility, database_flags, script_includes
from CreateTypedProfile import discover_package, discover_sources, sdk_paths, shared_defines
from GenerateTypedReflection import cpp_prelude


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

    def test_package_discovery_and_ambiguity(self):
        helper = self.root / "A.cpp"
        helper.touch()
        (self.root / "Types.generated.cpp").touch()
        self.assertEqual(discover_sources(self.root), (self.header, [self.source, helper]))
        (self.root / "Other.h").write_text('# include "Other.generated.h"\n')
        with self.assertRaisesRegex(ValueError, "found 2"):
            discover_sources(self.root)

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
                      owner_sees_template=False, template="v1", omit_header=False, target="a", additive=None):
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
