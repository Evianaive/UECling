"""The automatic link resolver must require both symbol and public-header evidence."""
from pathlib import Path
import gc
import json
import struct
import sys
import tempfile
from types import SimpleNamespace
import unittest
import weakref

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import digest, observed_module_names
from BuildTypedScripts import collect_diagnostics
from ResolveUeModules import ModuleIndex
from Win64UeImports import library_imports, object_imports, record_pcm_owners, resolve_imports

LOOKUP = b"__imp_?Lookup@FCollection@@QEAAHXZ"
OTHER = b"__imp_?Unused@FCollection@@QEAAHXZ"


def write_obj(path, *, big=False):
    # Defined and auxiliary entries, C imports and strings that don't belong
    # to an external symbol must never introduce additional libraries.
    records, names = bytearray(), bytearray()
    for symbol, section, storage, auxiliaries in (
            (LOOKUP, 0, 2, 0), (OTHER, 1, 2, 1), (OTHER, 0, 2, 0),  # fake symbol in aux record
            (OTHER, 0, 3, 0), (b"__imp_OS", 0, 2, 0)):
        fmt = "<III" + ("i" if big else "h") + "HBB"
        records.extend(struct.pack(fmt, 0, len(names) + 4, 0, section, 0, storage, auxiliaries))
        names.extend(symbol + b"\0")
    names.extend(b"__imp_?TextOnly\0")
    header = bytearray(56 if big else 20)
    if big:
        struct.pack_into("<4H", header, 0, 0, 0xffff, 2, 0x8664)
        header[12:28] = bytes.fromhex("c7a1bad1eebaa94baf20faf66aa4dcb8")
        struct.pack_into("<II", header, 48, len(header), 5)
    else:
        struct.pack_into("<HHIII", header, 0, 0x8664, 0, 0, len(header), 5)
    path.write_bytes(header + records + struct.pack("<I", 4 + len(names)) + names)


def write_lib(path, name):
    data = struct.pack(">II", 1, 0) + name + b"\0"
    member = b"/".ljust(48) + str(len(data)).encode().ljust(10) + b"\x60\n"
    path.write_bytes(b"!<arch>\n" + member + data)


class CppImportTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        self.obj = self.root / "test.obj"
        write_obj(self.obj)
        target = dict(Name="SampleEditor", Configuration="Development", Platform="Win64", Modules={}, Binaries=[])
        self.libs = {}
        self.inputs = []
        for name in ("Editor", "World", "Other", "IncludeOnly"):
            base = self.root / "Source" / name
            folder = base / "Public"
            folder.mkdir(parents=True)
            target["Modules"][name] = dict(Type="CPlusPlus", Directory=str(base),
                PublicIncludePaths=[str(folder)], PublicDependencyModules=[], PublicDefinitions=[])
            self.inputs.append(str(folder / "Collection.h"))
            dll = self.root / "Binaries/Win64" / f"UnrealEditor-{name}.dll"
            dll.parent.mkdir(parents=True, exist_ok=True)
            dll.touch()
            target["Binaries"].append(dict(Type="DynamicLinkLibrary", File=str(dll), Modules=[name]))
            lib = self.root / "Intermediate/Build/Win64/x64/UnrealEditor/Development" / name / dll.with_suffix(".lib").name
            lib.parent.mkdir(parents=True)
            self.libs[name] = lib
            write_lib(lib, LOOKUP if name in ("World", "IncludeOnly") else OTHER)
        target["Modules"]["Editor"].update(PublicDependencyModules=["World", "Other"],
                                           PublicIncludePathModules=["IncludeOnly"])
        self.index = ModuleIndex(target, dict(TargetName="SampleEditor", Modules=[]))

    def discover(self, extra=()):
        build = SimpleNamespace(actions={"obj-TU": {"inputs": self.inputs}}, path=Path, file_hash=digest,
                                binary_paths=set(), report=lambda _: None)
        libs = [str(self.libs["Editor"]), *map(str, extra)]
        link = dict(id="Test", objects=["TU"], libraries=libs)
        report = {"TU": dict(modules=["Editor"])}
        resolve_imports(build, self.index, report, link, {"TU": self.obj})
        return libs[1 + len(extra):], report["TU"].get("import_dependencies", [])

    def test_coff_records(self):
        for big in (True, False):
            write_obj(self.obj, big=big)
            self.assertEqual(object_imports(self.obj, digest(self.obj)), {LOOKUP})
        self.obj.write_bytes(self.obj.read_bytes()[:-4])
        self.assertFalse(object_imports(self.obj, digest(self.obj)))
        write_obj(self.obj, big=True)
        data = bytearray(self.obj.read_bytes())
        data[12] ^= 1  # Another anonymous COFF format, not BigObj.
        self.obj.write_bytes(data)
        self.assertFalse(object_imports(self.obj, digest(self.obj)))
        lib = self.libs["World"]
        self.assertEqual(library_imports(lib, digest(lib)), {LOOKUP})
        lib.write_bytes(lib.read_bytes()[:-1])
        self.assertFalse(library_imports(lib, digest(lib)))

    def test_pcm_witness_matches_the_real_path_before_expansion(self):
        pcm = self.root / "anything.pcm"
        unused = self.root / "unused.pcm"
        flags = ["-fno-implicit-modules", f"-fmodule-file=UEWorld={pcm}", f"-fmodule-file=UEOther={unused}"]
        inputs = {str(pcm), str(unused)}
        self.assertEqual(observed_module_names(flags, inputs, {pcm, self.obj}), ["UEWorld"])
        self.assertEqual(observed_module_names(flags, inputs, {self.obj}), [])
        self.assertIsNone(observed_module_names(flags[1:], inputs, {pcm}))
        self.assertIsNone(observed_module_names(flags, inputs, {self.root / "alternate" / pcm.name}))
        self.assertIsNone(observed_module_names(flags + [flags[1]], inputs, {pcm}))
        self.assertIsNone(observed_module_names(flags, set(), {pcm}))

    def test_only_an_exact_generated_map_can_name_pcm_owners(self):
        context = self.root / "module-context.json"
        mapping = self.root / "module.modulemap"
        build = SimpleNamespace(file_contexts={"TU": context}, path=Path,
                                native_module_sets={mapping: ("UEWorld", "UEOther")})
        report = {"TU": dict(pcm_candidates=["World", "Other"], header_module_map=str(mapping))}
        for data in ({}, {"depfile_modules": ["UEUnknown"]}):
            context.write_text(json.dumps(data))
            record_pcm_owners(build, report)
            self.assertNotIn("depfile_pcm_modules", report["TU"])
        context.write_text(json.dumps({"depfile_modules": ["UEWorld"]}))
        build.native_module_sets[mapping] = ()
        record_pcm_owners(build, report)
        self.assertNotIn("depfile_pcm_modules", report["TU"])
        build.native_module_sets[mapping] = ("UEWorld", "UEOther")
        record_pcm_owners(build, report)
        self.assertEqual(report["TU"]["depfile_pcm_modules"], ["World"])
        self.assertNotIn("import_dependencies", report["TU"])

    def test_transitive_header_and_cpp_import(self):
        self.assertEqual(self.discover(), ([str(self.libs["World"])], ["World"]))
        self.assertEqual(self.discover([self.libs["World"]]), ([], []))
        self.inputs.pop(1)  # Still declared by UBT, but no longer in the Clang dependencies.
        self.assertEqual(self.discover(), ([], []))

    def test_single_header_registrar_cannot_overwrite_authored_pcm_evidence(self):
        mapping = self.root / "module.modulemap"
        source, registrar = self.root / "source.json", self.root / "registrar.json"
        source.write_text(json.dumps({"depfile_modules": ["UEOther"]}))
        registrar.write_text(json.dumps({"depfile_modules": ["UEWorld"]}))
        for order in (["TU", "Registration"], ["Registration", "TU"]):
            entry = dict(pcm_candidates=["World", "Other"], header_module_map=str(mapping))
            report = {"TU": entry, "Registration": entry}
            contexts = {k: source if k == "TU" else registrar for k in order}
            build = SimpleNamespace(file_contexts=contexts, path=Path,
                                    native_module_sets={mapping: ("UEWorld", "UEOther")})
            self.assertEqual(record_pcm_owners(build, report), {"TU": ["Other"], "Registration": ["World"]})
            self.assertEqual(entry["depfile_pcm_modules"], ["Other"])

    def test_generated_object_must_consume_its_own_headers(self):
        body = self.root / "body.obj"
        write_obj(body)
        body.write_bytes(body.read_bytes().replace(LOOKUP, OTHER))
        entry = {"modules": ["Editor"]}
        report = {"TU": entry, "Registration": entry}
        objects = {"TU": body, "Registration": self.obj}
        inputs = {"obj-TU": {"inputs": self.inputs}, "obj-Registration": {"inputs": []}}
        build = SimpleNamespace(actions=inputs, path=Path, file_hash=digest, binary_paths=set(), report=lambda _: None)
        link = dict(id="Both", objects=list(objects), libraries=[str(self.libs["Editor"])])
        resolve_imports(build, self.index, report, link, objects)
        self.assertNotIn("import_dependencies", entry)
        inputs["obj-Registration"]["inputs"] = self.inputs
        resolve_imports(build, self.index, report, link, objects)
        self.assertEqual(entry["import_dependencies"], ["World"])

    def test_consumed_headers_do_not_pin_old_targets(self):
        self.assertEqual(self.discover()[1], ["World"])
        old = weakref.ref(self.index)
        del self.index
        gc.collect()
        self.assertIsNone(old())

    def test_lld_points_to_source_not_object_or_next_symbol(self):
        log = self.root / "worker.log"
        log.write_text(
            "lld-link: error: undefined symbol: void A()\n"
            ">>> referenced by C:/Build/One.obj\n"
            "lld-link: error: undefined symbol: void B()\n"
            ">>> referenced by C:/Project With Spaces/Scripts/Rules.inl:7\n"
            ">>>               C:/Build/File.obj:(int __cdecl Caller(void))\n"
            ">>> referenced by C:/Project With Spaces/Scripts/Other.cpp:18\n"
            "lld-link: error: undefined symbol: void C()\n"
            ">>> referenced by D:/Project/Scripts/File.cpp:35:12\n", encoding="utf-8")
        result = {"diagnostics": []}
        collect_diagnostics(SimpleNamespace(logs=[("link", log)]), result)
        first, second, third = result["diagnostics"]
        self.assertNotIn("path", first)
        self.assertEqual(second["path"], "C:/Project With Spaces/Scripts/Rules.inl")
        self.assertEqual((second["line"], second["column"]), (7, 0))
        self.assertEqual((third["path"], third["line"], third["column"]), ("D:/Project/Scripts/File.cpp", 35, 12))

    def test_imports_reject_ambiguous_and_changed_archives(self):
        self.assertEqual(self.discover()[1], ["World"])
        write_lib(self.libs["Other"], LOOKUP)
        self.assertEqual(self.discover(), ([], []))
        write_lib(self.libs["World"], OTHER)
        self.assertEqual(self.discover()[1], ["Other"])
        write_lib(self.libs["Other"], OTHER)
        self.assertEqual(self.discover(), ([], []))


if __name__ == "__main__":
    unittest.main()
