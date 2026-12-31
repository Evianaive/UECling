"""Contracts for independent registration, read-only compilation and cache ownership."""
import json
import os
from pathlib import Path
from types import SimpleNamespace
import sys
import tempfile
from threading import Event, get_ident
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import BuildIncremental
from BuildTypedScripts import TypedBuild
import NativeUht
import PropertyReload
import ResolveUeModules
import TypedBuildService
from CreateTypedProfile import discover_package


class SessionRegistrationTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.header = self.root / "Points.h"
        self.header.write_text('#include "Points.generated.h"\nUSTRUCT()\nstruct FPoint { GENERATED_BODY() };\n',
                               encoding="utf-8")
        self.init = '''
static FPackageRegistrationInfo Z_Registration_Info_UPackage__Script_Scripts;
static const UECodeGen_Private::FPackageParams PackageParams = {
    "/Script/Scripts", nullptr, 0
};
static FRegisterCompiledInInfo Z_CompiledInDeferPackage_Probe(Z_Construct_UPackage__Script_Scripts, TEXT("/Script/Scripts"), info);
'''
        self.cpp = '''
#include "Points.h"
extern UScriptStruct* Z_Construct_UScriptStruct_FImported();
#define UHT_STATICS Z_CompiledInDeferFile_FID_Test_Statics
static constexpr FStructRegisterCompiledInInfo ScriptStructInfo[] = {
    { Z_Construct_UScriptStruct_FPoint, MakeOps, TEXT("Point"), &Reg, CONSTRUCT_RELOAD_VERSION_INFO(FStructReloadVersionInfo, sizeof(FPoint), 1U) },
};
static FRegisterCompiledInInfo Z_CompiledInDeferFile_FID_Test{
    TEXT("/Script/Scripts"), nullptr, 0, UHT_STATICS::ScriptStructInfo, 1 };
'''

    def test_struct_only_needs_no_authored_cpp_or_dummy_class(self):
        self.assertEqual(discover_package(self.root), (self.header, [], []))
        self.assertTrue(NativeUht.use_uht(self.header))
        structs = []
        code, classes = NativeUht._adapt("Scripts", [(self.header, "", self.cpp)], self.init, "", structures=structs)
        self.assertEqual(classes, [])
        self.assertEqual(structs, [dict(path="/Script/Scripts.Point", source=dict(path=str(self.header), line=3))])
        self.assertIn("UEClingInstallScriptStructs()", code)
        self.assertNotIn("UEClingInstallTypedScript()", code)
        self.assertIn("UEClingSelectSessionPackage", code)
        self.assertIn("UEClingPackage_Scripts::Ansi, nullptr", code)
        self.assertIn("Z_Construct_UPackage__Script_Scripts, UEClingPackage_Scripts::Wide", code)
        self.assertIn("UEClingPackage_Scripts::Wide, nullptr, 0", code)
        self.assertIn("ProcessNewlyLoadedUObjects(FName(UEClingPackage_Scripts::Wide + 8))", code)
        self.assertEqual(list(self.root.iterdir()), [self.header])

    def test_unknown_registration_shapes_fail_before_dll_creation(self):
        for init, body in ((self.init.replace("FPackageParams", "FNewParams"), self.cpp),
                           (self.init, self.cpp.replace("MakeOps, TEXT", "MakeOps, NEW_TEXT")),
                           (self.init, self.cpp.replace('TEXT("/Script/Scripts")', "OtherPackage"))):
            with self.subTest(init=init, body=body), self.assertRaises(ValueError):
                NativeUht._adapt("Scripts", [(self.header, "", body)], init, "")

    def test_only_generated_package_uses_are_redirected(self):
        metadata = 'const char* Meta[] = {\n    "/Script/Scripts", "Value" };\n'
        literal = 'const TCHAR* Other = TEXT("/Script/Scripts");'
        code, _ = NativeUht._adapt("Scripts", [(self.header, "", self.cpp + metadata + literal)], self.init, "")
        self.assertIn(metadata + literal, code)
        declaration = '    DECLARE_CLASS2(UProbe, UObject, 0, 0, TEXT("/Script/Scripts"), Factory)'
        header = PropertyReload.package_header(declaration + "\n" + literal, "Scripts")
        self.assertIn("0, 0, UEClingPackage_Scripts::Wide, Factory", header)
        self.assertIn(literal, header)
        with self.assertRaises(ValueError):
            PropertyReload.package_header(declaration.replace("Scripts", "Unknown"), "Scripts")

    def test_class_header_has_priority_over_sibling_struct(self):
        cls = self.root / "ZClass.h"
        cls.write_text('#include "ZClass.generated.h"\nUCLASS() class UZClass : public UObject {};\n', encoding="utf-8")
        self.assertEqual(discover_package(self.root), (cls, [], [self.header]))
        src = cls.with_suffix(".cpp")
        src.touch()
        self.assertEqual(discover_package(self.root), (cls, [src], [self.header]))

    def versioned_init(self):
        return self.init.replace('"/Script/Scripts", nullptr, 0', '''"/Script/Scripts",
    nullptr,
    0,
    PKG_CompiledIn | 0x00000000,
    0x00112233,
    0xAAbbCCdd,
    METADATA_PARAMS(0, nullptr)''').replace(
            ', info);', ', info, CONSTRUCT_RELOAD_VERSION_INFO(FPackageReloadVersionInfo, 0x00112233, 0xAAbbCCdd));')

    def test_package_version_only_detaches_matching_hash_fields(self):
        meta = 'const char* Note = "0x00112233";\n'
        original = self.versioned_init() + meta
        cpp, version = NativeUht.split_package_version(original, "Scripts")
        self.assertIn(meta, cpp)
        self.assertIn("PKG_CompiledIn | 0x00000000", cpp)
        self.assertEqual(cpp.count("UEClingPackageVersion_Scripts[0]"), 2)
        self.assertEqual(cpp.count("UEClingPackageVersion_Scripts[1]"), 2)
        self.assertEqual(version, "extern const unsigned int UEClingPackageVersion_Scripts[2] = "
                                  "{0x00112233, 0xAAbbCCdd};\n")
        changed, other = NativeUht.split_package_version(
            self.versioned_init().replace("0x00112233", "0x00000000") + meta, "Scripts")
        self.assertEqual(cpp, changed)
        self.assertNotEqual(other, version)
        for bad in (self.init, original * 2, original.replace("0x00112233", "0x12345678", 1),
                    original.replace("static const UE", "static constexpr UE"),
                    original.replace("PKG_CompiledIn | ", "")):
            self.assertEqual(NativeUht.split_package_version(bad, "Scripts"), (bad, None))

    def test_managed_service_only_adopts_after_all_validation(self):
        header = self.root / 'Probe.h'
        generated = 'DECLARE_CLASS(UProbe, UEngineSubsystem, 0, 0, TEXT("/Script/Scripts"), Factory)'
        cpp = '''#include "Probe.h"
FClassRegistrationInfo Z_Registration_Info_UClass_UProbe;
#define UHT_STATICS Z_Construct_UClass_UProbe_Statics
static constexpr FClassParams Params{};
#undef UHT_STATICS
static FRegisterCompiledInInfo Z_CompiledInDeferFile_FID_Probe{ TEXT("/Script/Scripts"), ClassInfo, 1 };
'''
        bridge = Path(NativeUht.__file__).with_name("NativeUhtBridge.inl").read_text(encoding="utf8")
        for marker in ('', 'meta=(UEClingAutoActivate="true")'):
            with self.subTest(marker=marker):
                header.write_text(f"UCLASS({marker}) class UProbe : public UEngineSubsystem {{}};", encoding="utf8")
                code, _ = NativeUht._adapt("Scripts", [(header, generated, cpp)], self.init, bridge)
                apply = code.split("bool UEClingApplyTypedScript(", 1)[1].split("return true;", 1)[0]
                self.assertEqual("AdoptConstructor" in apply, bool(marker))
                if marker:
                    self.assertLess(apply.index("CheckClass"), apply.index("GetBoolMetaData"))
                    self.assertLess(apply.index("Bind("), apply.index("AdoptConstructor"))

    def test_detached_entry_uses_per_class_bindings_and_keeps_script_inheritance(self):
        def unit(name, parent):
            header = self.root / (name + ".h")
            header.write_text(f"UCLASS() class {name} : public {parent} {{}};", encoding="utf-8")
            generated = f'DECLARE_CLASS({name}, {parent}, 0, 0, TEXT("/Script/Scripts"), Factory)'
            cpp = f'''
#include "{name}.h"
FClassRegistrationInfo Z_Registration_Info_UClass_{name};
#define UHT_STATICS Z_Construct_UClass_{name}_Statics
static constexpr FClassNativeFunction Funcs[] = {{ Foo }};
#undef UHT_STATICS
static FRegisterCompiledInInfo Z_CompiledInDeferFile_FID_{name}{{ TEXT("/Script/Scripts"), ClassInfo, 1 }};
'''
            return header, generated, cpp

        bridge = Path(NativeUht.__file__).with_name("NativeUhtBridge.inl").read_text(encoding="utf-8")
        self.header.write_text(self.header.read_text(encoding="utf-8").replace(
            "USTRUCT()", "USTRUCT(meta=(UEClingSchemaOnly))"), encoding="utf-8")
        units = [unit("ACharacter", "AActor"), unit("AHero", "ACharacter"), (self.header, "", self.cpp)]
        pieces, data = [], []
        code, _ = NativeUht._adapt("Scripts", units, self.versioned_init(), bridge, split=pieces, version=data)
        self.assertEqual(len(data), 1)
        self.assertEqual(len(pieces), 3)
        self.assertIn("UEClingSuper_ACharacter()", code)
        self.assertIn("ACharacter::Super::StaticClass()", pieces[0])
        self.assertIn('FindObject<UClass>(Package, TEXT("Character"))', code)
        self.assertNotIn("UEClingSuper_AHero", code)
        self.assertNotIn("@CLASS_BINDINGS@", code)
        self.assertIn("UEClingExtendSchema(", code)
        for i, name in enumerate(("ACharacter", "AHero")):
            self.assertIn(f"BindingFor<{name}>()", pieces[i])
            self.assertNotIn(f"BindingFor<{name}>()", pieces[1-i])
            self.assertNotIn(f"sizeof({name})", code)
            self.assertIn(f"CheckClass(UEClingBinding_{name}(),", code)
            self.assertIn(f"AdoptConstructor(UEClingBinding_{name}(),", code)
            self.assertNotIn(f"AdoptConstructor<{name}>", code)
        for header, _, _ in units:
            self.assertNotIn(header.as_posix(), code)
        for init, selected in ((self.init, units), (self.versioned_init(), units[:1])):
            fallback = []
            old, _ = NativeUht._adapt("Scripts", selected, init, bridge, split=[], version=fallback)
            self.assertEqual(fallback, [])
            self.assertIn("CheckClass<ACharacter>", old)
            self.assertNotIn("UEClingPackageVersion_Scripts", old)

    def test_only_the_known_uht_native_array_uses_the_pointer_count_overload(self):
        call = "FNativeFunctionRegistrar::RegisterFunctions(Class, \t\tMakeConstArrayView(UHT_STATICS::Funcs));"
        body = ("#define UHT_STATICS Z_Construct_UClass_AHero_Statics\n"
                "\tstatic constexpr UE::CodeGen::FClassNativeFunction Funcs[] = {\n\t};\n"
                '\tconst char* Annotation = "' + call + '";\n'
                "\t" + call + "\n#undef UHT_STATICS\n")
        spelling = "MakeConstArrayView(UHT_STATICS::Funcs, UE_ARRAY_COUNT(UHT_STATICS::Funcs))"
        changed = body.replace("\t" + call, "\t" + call.replace("MakeConstArrayView(UHT_STATICS::Funcs)", spelling))
        unknown = body.replace("FClassNativeFunction", "OtherTable")
        self.assertEqual(NativeUht._native_function_views(body + unknown + body + call),
                         changed + unknown + changed + call)

    def test_split_preserves_package_order_private_tables_and_unchanged_sibling(self):
        cls = self.root / "Character.h"
        cls.write_text("UCLASS() class ACharacter : public AActor {};", encoding="utf-8")
        generated = 'DECLARE_CLASS(ACharacter, AActor, 0, 0, TEXT("/Script/Scripts"), Factory)'
        code = '''
#include "Character.h"
FClassRegistrationInfo Z_Registration_Info_UClass_ACharacter;
#define UHT_STATICS Z_Construct_UClass_ACharacter_Statics
static constexpr FClassNativeFunction Funcs[] = { Foo };
#undef UHT_STATICS
static FRegisterCompiledInInfo Z_CompiledInDeferFile_FID_Character{ TEXT("/Script/Scripts"), ClassInfo, 1 };
'''
        bridge = (Path(NativeUht.__file__).parent / "NativeUhtBridge.inl").read_text(encoding="utf-8")
        def adapt(body, pieces):
            return NativeUht._adapt("Scripts", [(cls, generated, body), (self.header, "", self.cpp)],
                                    self.init, bridge, split=pieces)[0]
        pieces = []
        source = adapt(code, pieces)
        self.assertEqual(len(pieces), 2)
        self.assertIn("UEClingTable_ACharacter()", source)
        self.assertIn("UEClingTable_ScriptStructInfo_1()", source)
        self.assertNotIn("Z_Construct_UClass_ACharacter_Statics::Funcs", source)
        self.assertIn("Z_Construct_UClass_ACharacter_Statics::Funcs", pieces[0])
        self.assertIn("UE_ARRAY_COUNT(Z_Construct_UClass_ACharacter_Statics::Funcs)", pieces[0])
        self.assertNotIn("UE_ARRAY_COUNT(Z_CompiledInDeferFile_FID_Test_Statics::ScriptStructInfo)", pieces[1])
        self.assertIn("Z_CompiledInDeferFile_FID_Test_Statics::ScriptStructInfo", pieces[1])
        self.assertEqual(source.count("UEClingSelectSessionPackage("), 1)
        self.assertIn("    UEClingRegisterFile_0();\n    UEClingRegisterFile_1();", source)
        for i, piece in enumerate(pieces):
            self.assertNotIn("UEClingSelectSessionPackage", piece)
            self.assertNotIn("static void UEClingRegisterFile_", piece)
            self.assertIn("UEClingPackage_Scripts::Wide", piece)
            self.assertLess(piece.index(f"void UEClingRegisterFile_{i}()"),
                            piece.index("static FRegisterCompiledInInfo"))
        updated = []
        self.assertEqual(source, adapt(code.replace("Foo", "Bar"), updated))
        self.assertNotEqual(pieces[0], updated[0])
        self.assertEqual(pieces[1], updated[1])
        joined = adapt(code, None)
        self.assertIn("static void UEClingRegisterFile_0()", joined)
        self.assertNotIn("UEClingTable_", joined)
        with self.assertRaisesRegex(ValueError, "registration package"):
            adapt(code.replace('TEXT("/Script/Scripts")', "OtherPackage"), [])


class BuildOwnershipTests(unittest.TestCase):
    @unittest.skipUnless(os.getenv("UECLING_TEST_WORKER"), "Set UECLING_TEST_WORKER to the Win64 Worker")
    def test_only_native_pcm_can_ignore_the_generated_include_set(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            source, native, cache = root / "Scripts", root / "Native", root / "Cache"
            for path in (source, native, cache):
                path.mkdir()
            header = native / "Native.h"
            header.write_text("#pragma once\nconstexpr int NativeValue = 1;\n")
            mapping = native / "module.modulemap"
            mapping.write_text('module UESample { header "Native.h" export * }\n')
            profile = dict(version=1, directory=str(source), cache=str(cache), worker=os.environ["UECLING_TEST_WORKER"])
            body = source / "Script.cpp"

            def build(suffix, *, eligible=True, option="1"):
                generated = cache / "typed-current" / suffix
                generated.mkdir(parents=True, exist_ok=True)
                (generated / "Sample.generated.h").write_text(f"constexpr int Sample = {len(suffix)};\n")
                body.write_text('#include "Native.h"\n#include "Sample.generated.h"\n'
                                'int Compute() { return NativeValue + Sample; }\n')
                compiler = TypedBuild(root / "plan.json", profile)
                compiler.generated_include = compiler.script_header_root = generated
                if eligible:
                    compiler.native_module_sets[mapping] = ("UESample",)
                item = dict(source=str(body), id="Script", arguments=["-std=c++20", "-DABI=" + option],
                            header_module_map=str(mapping), include_dirs=[str(generated), str(native)])
                obj = compiler.compile(item, None, "obj")
                context = json.loads(compiler.file_contexts["Script"].read_text(encoding="utf-8"))
                self.assertIn(generated.as_posix(), context["arguments"])
                if eligible:
                    self.assertEqual(context["arguments"], BuildIncremental.readonly_module_args(
                        context["arguments"], context["pcm"]))
                    self.assertEqual(context["arguments"].count("-fno-implicit-modules"), 1)
                    self.assertEqual(sum(x.startswith("-fmodule-file=UESample=") for x in context["arguments"]), 1)
                    self.assertFalse(any(x.startswith("-fmodules-cache-path=") for x in context["arguments"]))
                pcm, = map(Path, context["pcm"])
                return obj, (pcm, pcm.stat().st_mtime_ns, BuildIncremental.digest(pcm))

            first, shared = build("a")
            second, same = build("abc")
            self.assertNotEqual(first, second)
            self.assertEqual(shared, same)
            self.assertNotIn("typed-current", (shared[0].parents[1] / "native.rsp").read_text(encoding="utf-8"))
            other, other_pcm = build("abc", option="2")
            self.assertNotEqual(shared, other_pcm)
            self.assertEqual((other, other_pcm), build("abc", option="2"))
            stamp = header.stat()
            header.write_text("#pragma once\nconstexpr int NativeValue = 2;\n")
            os.utime(header, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
            rebuilt, updated = build("abc", option="2")
            self.assertNotEqual(other, rebuilt)
            self.assertNotEqual(other_pcm, updated)
            self.assertNotEqual(build("a", eligible=False)[1], build("abc", eligible=False)[1])

    def test_fold_only_verified_physical_pcm_aliases(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        logical, physical = root / "pcm", root / "backing"
        logical.mkdir()
        physical.mkdir()
        source, other, changed = (physical / n for n in ("Source.h", "Other.pcm", "Changed.pcm"))
        real, alias = physical / "Core.pcm", logical / "Core.pcm"
        for file in (real, source, other, changed, logical / changed.name):
            file.write_bytes(b"same bytes")
        alias.hardlink_to(real)
        (logical / "Source.h").hardlink_to(source)
        (logical / other.name).hardlink_to(other)
        dependencies = {real, source, other, changed}
        inputs = {str(alias): "one", str(logical / changed.name): "two", str(logical / source.name): "three"}
        BuildIncremental.bind_pcm_paths(dependencies, inputs, logical, physical)
        self.assertEqual(dependencies, {alias, source, other, changed})

    def test_scan_submission_overlaps_workers_but_publishes_in_plan_order(self):
        main, seen, published = get_ident(), [], []
        gate = Event()
        class Compiler:
            scan_jobs = 4
            def add_engine_source(self, node):
                seen.append(node["id"])
        def submit(build, node, work, automatic, writer, reader, pool):
            key = node["id"]
            def read():
                if key == "a":
                    self.assertTrue(gate.wait(3))
                else:
                    gate.set()
                return key, get_ident()
            if key == "cached":
                return key
            pending = pool.submit(read)
            def publish():
                name, thread = pending.result()
                self.assertNotEqual(thread, main)
                self.assertEqual(get_ident(), main)
                published.append(name)
                return name
            return publish
        compiler = Compiler()
        nodes = [dict(id=n) for n in ("a", "cached", "b")]
        with patch.object(ResolveUeModules, "scan_entries", side_effect=submit):
            self.assertEqual(ResolveUeModules.scan_nodes(compiler, compiler, nodes, None, True, None, None),
                             ["a", "cached", "b"])
        self.assertEqual(seen, ["a", "cached", "b"])
        self.assertEqual(published, ["a", "b"])

    def test_scan_likely_misses_first_still_checks_and_publishes_in_order(self):
        submitted, published = [], []
        class Compiler:
            scan_jobs = 2
            registration_directory = Path("generated")
            changed_script_stems = {"changed"}
            def add_engine_source(self, node):
                pass
        def submit(build, node, *_):
            name = node["id"]
            submitted.append(name)
            if name == "other":
                return name
            return lambda: published.append(name) or name
        compiler = Compiler()
        order = ["other", "transitive", "changed", "registration"]
        nodes = [dict(id=n, source=n+".cpp") for n in order]
        nodes[-1]["source"] = "generated/Registration.cpp"
        with patch.object(ResolveUeModules, "scan_entries", side_effect=submit):
            result = ResolveUeModules.scan_nodes(compiler, compiler, nodes, None, True, None, None)
        self.assertEqual(submitted, ["registration", "changed", "other", "transitive"])
        self.assertEqual(published, order[1:])
        self.assertEqual(result, order)

    def test_scanner_snapshot_hashes_uncached_tools_together(self):
        from threading import Barrier
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        editor = TypedBuildService.EditorBuild.__new__(TypedBuildService.EditorBuild)
        editor.current_stage, editor.scan_jobs, editor.hashes = "modules", 4, {}
        tools = [root / key for key in ("Compiler.exe", "clangCppInterOp.dll", "Companion.exe")]
        editor.worker, editor.scan_executable = tools[0], tools[2]
        editor.binary_paths = set(tools)
        for i, path in enumerate(tools):
            path.write_bytes(bytes([i]) * 100)
        expected = {str(p): BuildIncremental.digest(p) for p in tools}
        owner = get_ident()
        seen = []
        barrier = Barrier(2, timeout=8)

        def check(path, fallback):
            self.assertEqual(get_ident(), owner)
            return expected[str(path)] if path == tools[0] else fallback(path)

        def read(path):
            self.assertNotEqual(get_ident(), owner)
            seen.append(path)
            barrier.wait()
            return BuildIncremental.digest(path)

        editor.binary_cache = unittest.mock.Mock()
        editor.binary_cache.digest.side_effect = check
        with patch.object(TypedBuildService, "digest", side_effect=read):
            self.assertEqual(editor.snapshot(iter([*tools, *tools])), expected)
            self.assertEqual(editor.snapshot(tools), expected)
        self.assertCountEqual(seen, tools[1:])
        self.assertEqual(editor.binary_cache.digest.call_count, 3)
        editor.hashes.clear()
        stamp = tools[-1].stat()
        tools[-1].write_bytes(b"z" * 100)
        os.utime(tools[-1], ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        self.assertNotEqual(editor.snapshot(tools), expected)

    def test_scanner_snapshot_never_fills_missing_files_or_commits_partial_hashes(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        editor = TypedBuildService.EditorBuild.__new__(TypedBuildService.EditorBuild)
        editor.current_stage, editor.scan_jobs, editor.hashes = "modules", 4, {}
        tools = [root / key for key in ("Compiler.exe", "clangCppInterOp.dll", "Companion.exe")]
        editor.worker, editor.scan_executable = tools[0], tools[2]
        editor.binary_paths = set(tools)
        editor.binary_cache = unittest.mock.Mock()
        editor.binary_cache.digest.side_effect = lambda path, fallback: fallback(path)
        for path in tools[:2]:
            path.write_bytes(b"ok")
        with self.assertRaises(FileNotFoundError):
            editor.snapshot(tools)
        self.assertEqual(editor.hashes, {})
        # With one file requested, do not probe the other, missing tools.
        self.assertEqual(editor.snapshot(tools[:1]), {str(tools[0]): BuildIncremental.digest(tools[0])})
        editor.hashes.clear()
        tools[-1].write_bytes(b"fixed")
        expected = {str(p): BuildIncremental.digest(p) for p in tools}
        with patch.object(TypedBuildService, "ThreadPoolExecutor", side_effect=AssertionError):
            editor.scan_jobs = 1
            self.assertEqual(editor.snapshot(tools), expected)
            editor.hashes.clear()
            editor.current_stage, editor.scan_jobs = "generate", 4
            self.assertEqual(editor.snapshot(tools), expected)

    def test_scanner_snapshot_all_journal_hits_skip_executor(self):
        editor = TypedBuildService.EditorBuild.__new__(TypedBuildService.EditorBuild)
        editor.current_stage, editor.scan_jobs, editor.hashes = "modules", 4, {}
        tools = [Path(k) for k in ("Compiler.exe", "clangCppInterOp.dll", "Companion.exe")]
        editor.worker, editor.scan_executable = tools[0], tools[2]
        editor.binary_paths = set(tools)
        editor.binary_cache = unittest.mock.Mock()
        editor.binary_cache.digest.side_effect = lambda path, fallback: str(path)
        with patch.object(TypedBuildService, "ThreadPoolExecutor", side_effect=AssertionError):
            self.assertEqual(editor.snapshot(tools), {str(p): str(p) for p in tools})
        self.assertEqual(editor.binary_cache.digest.call_count, 3)

    def test_parallel_fallback_still_checks_every_pcm(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (root / "pcm").mkdir()
        editor = TypedBuildService.EditorBuild.__new__(TypedBuildService.EditorBuild)
        editor.scan_jobs, editor.cache, editor.hashes, editor.pcm_check_seconds = 4, root, {}, 0.
        owner = get_ident()
        files = [root / "pcm" / f"module{i}.pcm" for i in range(4)]
        for i, path in enumerate(files):
            path.write_bytes(bytes([i]) * 100)
        expected = {str(f): BuildIncremental.digest(f) for f in files}
        def check(path, fallback):
            self.assertEqual(get_ident(), owner)
            return expected[str(path)] if path == files[0] else fallback(path)
        editor.binary_cache = unittest.mock.Mock()
        editor.binary_cache.digest.side_effect = check
        self.assertTrue(editor.unchanged(expected))
        self.assertEqual(editor.hashes, expected)
        self.assertEqual(editor.binary_cache.digest.call_count, 4)
        editor.hashes.clear()
        files[-1].write_bytes(b"X" * 100)
        self.assertFalse(editor.unchanged(expected))
        editor.hashes.clear()
        files[-1].unlink()
        self.assertFalse(editor.unchanged(expected))

    def test_duplicate_object_ids_fail_before_scheduling(self):
        editor = TypedBuildService.EditorBuild.__new__(TypedBuildService.EditorBuild)
        editor.overlap_registration = True
        with self.assertRaisesRegex(ValueError, "Duplicate"):
            editor.objects([dict(id="Registration"), dict(id="registration", header_module_map="a")], {})

    def test_version_worker_and_hits_finish_before_any_new_obj_compiler(self):
        for case in ("edit", "other-miss", "all-hit", "version-hit", "version-error", "retry"):
            with self.subTest(case=case), TypedBuildService.FileClonePool(2) as pool:
                main, started, release, finished = get_ident(), Event(), Event(), Event()
                editor = TypedBuildService.EditorBuild.__new__(TypedBuildService.EditorBuild)
                editor.file_parent = pool
                editor.clone_registration = editor.overlap_registration = True
                editor.clone_objects = {"A", "B", "registration"}
                editor.note = editor.record_log = lambda _: None
                nodes = [dict(id=k) for k in ("A", "B", "registration-version", "registration")]
                editor.package_version_node = nodes[-2]
                calls = []

                def confirm(_):
                    calls.append("check")
                    if case == "retry":
                        raise TypedBuildService.RetryDiscovery("receipt")

                editor.early_clones = SimpleNamespace(
                    ready={},
                    pending={0: (SimpleNamespace(name="A.obj"), {}, None)},
                    start_deferred=lambda _: calls.append("deferred"),
                    drain=lambda _: calls.append("drain"),
                    discovery=SimpleNamespace(check=confirm, check_consumed=lambda: calls.append("consumed")))

                def worker(response, log):
                    self.assertNotEqual(main, get_ident())
                    started.set()
                    self.assertTrue(release.wait(5))
                    finished.set()
                    if case == "version-error":
                        raise ValueError("data compiler")
                    return 1.

                def compile_unit(node, parent, suffix, *, overlap=None, before_miss=None):
                    self.assertEqual(main, get_ident())
                    name = node["id"]
                    if node is editor.package_version_node:
                        if case != "version-hit":
                            overlap("data.rsp", "data.log")
                    else:
                        calls.append(name)
                        if name == "registration" and case != "version-hit":
                            self.assertTrue(started.wait(5))
                            release.set()
                        if name == ("B" if case == "other-miss" else "A") and case != "all-hit":
                            before_miss()
                            self.assertIn("check", calls)
                            self.assertTrue(finished.is_set() or case == "version-hit")
                            calls.append("compile")
                    return name + ".obj"

                editor.compile, editor.compile_registration = compile_unit, worker
                if case in ("version-error", "retry"):
                    error = ValueError if case == "version-error" else TypedBuildService.RetryDiscovery
                    with self.assertRaises(error):
                        editor.objects(nodes, {})
                    self.assertNotIn("compile", calls)
                    self.assertNotIn("consumed", calls)
                    self.assertTrue(finished.is_set())
                else:
                    self.assertEqual(list(editor.objects(nodes, {})), [n["id"] for n in nodes])
                    self.assertEqual(calls[-1], "consumed")
                    self.assertEqual(calls.count("compile"), int(case != "all-hit"))
                self.assertEqual(calls[:3], ["deferred", "registration", "B"])
                self.assertEqual(calls.count("deferred"), 1)
                self.assertEqual(calls.count("drain"), 1)
                self.assertEqual(calls.count("check"), 1)
                self.assertIsNone(pool.fill)

    def test_registration_missing_pcm_retries_but_a_cpp_error_propagates(self):
        nodes = [dict(id="Body"), dict(id="registration", header_module_map="a")]
        missing = ("fatal error: module 'NewDependency' is needed but has not been provided, "
                   "and implicit use of module files is disabled")
        for failure in (None, missing, "error: undeclared identifier"):
            with self.subTest(failure=failure):
                main = get_ident()
                entered, release = Event(), Event()
                editor = TypedBuildService.EditorBuild.__new__(TypedBuildService.EditorBuild)
                editor.overlap_registration = True
                editor.note = lambda line: None
                logs, actions = [], []
                editor.record_log = logs.append

                def worker(response, log):
                    self.assertNotEqual(main, get_ident())
                    entered.set()
                    self.assertTrue(release.wait(3))
                    if failure:
                        raise ValueError(failure)
                    return 1.

                def compile_unit(node, parent, suffix, *, overlap=None):
                    self.assertEqual(main, get_ident())
                    if node["id"] == "registration":
                        try:
                            overlap("reader.rsp", "reader.log")
                        except BuildIncremental.MissingReadOnlyModule:
                            actions.append("writer")
                    else:
                        self.assertTrue(entered.wait(3))
                        actions.append(node["id"])
                        release.set()
                    return node["id"] + ".obj"
                editor.compile = compile_unit
                editor.compile_registration = worker
                if failure and failure != missing:
                    with self.assertRaisesRegex(ValueError, "undeclared identifier"):
                        editor.objects(nodes, {})
                else:
                    self.assertEqual(editor.objects(nodes, {}), {"Body": "Body.obj", "registration": "registration.obj"})
                self.assertEqual(actions, ["Body", "writer"] if failure == missing else ["Body"])
                self.assertEqual(logs, [] if failure == missing else ["reader.log"])


if __name__ == "__main__":
    unittest.main()
