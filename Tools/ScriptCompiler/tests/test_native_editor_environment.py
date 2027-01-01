"""The Editor surface owns only its fixed includes. Sessions receive immutable module bindings."""
import json
import os
from pathlib import Path
import re
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
from BuildIncremental import notebook_context, readonly_module_args
import NativeEditorEnvironment as native
from NativeSearch import NativeSearch
from TypedBuildService import configure_service, service_options
from NativeEditorEnvironment import EDITOR_IMPORTS, SOURCE, SURFACE, resolve_surface, validate_context


class EditorEnvironment(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.src = self.root / "EditorSurface.cpp"
        self.src.write_bytes(SOURCE)
        self.public = {name: self.root / name / "Public" for name in EDITOR_IMPORTS}
        self.libs = {name: self.root / ("UnrealEditor-" + name + ".lib") for name in EDITOR_IMPORTS}
        self.args = ["-fno-implicit-module-maps"]
        self.headers = {}
        for name, path in self.public.items():
            path.mkdir(parents=True)
            self.libs[name].touch()
            self.args.extend(["-I", str(path), "-D" + name.upper() + "_API=DLLIMPORT"])
        for owner, name in SURFACE:
            header = self.public[owner] / name
            header.parent.mkdir(exist_ok=True, parents=True)
            header.touch()
            self.headers[header] = dict(module=owner, include=name, header=str(header))
        self.node = dict(id="EditorSurface", source=str(self.src), include_dirs=list(self.public.values()),
                         system_include_dirs=[])
        self.build = SimpleNamespace(path=Path, file_contexts={}, snapshot=lambda paths: sorted(map(str, paths)))
        self.index = SimpleNamespace(modules={k: dict(Directory=p.parent) for k, p in self.public.items()},
                                     native_header=self.headers.get, library=self.libs.get)
        self.pcm = self.root / "UECore-test.pcm"
        self.pcm.touch()

    def context(self):
        return dict(identity="example", pcm=[str(self.pcm)], arguments=readonly_module_args(self.args, [str(self.pcm)]),
                    libraries=list(map(str, self.libs.values())))

    def test_repeated_bindings_recheck_required_libraries_on_disk(self):
        ctx = self.context()
        extra = self.root / "Plugin" / self.libs["UMG"].name
        ctx["libraries"].extend([str(extra), "UnrealEditor-UMG.lib", "other.lib"])
        validate_context(ctx)
        self.libs["UMG"].unlink()
        with self.assertRaisesRegex(ValueError, "Missing Editor import library for UMG"):
            validate_context(ctx)
        extra.parent.mkdir()
        extra.touch()
        validate_context(ctx)

    def test_editor_graph_is_explicit_and_separate(self):
        for value, expected in (("", None), ("off", None), ("Direct", "direct"), (" observed ", "observed")):
            with patch.dict(os.environ, {"UECLING_EDITOR_PCM_GRAPH": value}):
                self.assertEqual(native.graph_mode(), expected)
        with patch.dict(os.environ, {"UECLING_EDITOR_PCM_GRAPH": "all"}):
            with self.assertRaises(ValueError):
                native.graph_mode()

    def test_runtime_and_driver_require_identical_editor_modules(self):
        code = (TOOLS.parents[1] / "Source/ClingRuntime/Private/ClingInterpreterWorker.cpp").read_text(encoding="utf-8-sig")
        block = code.split("EditorImports[] = {", 1)[1].split("};", 1)[0]
        self.assertEqual(tuple(re.findall(r'TEXT\("(\w+)"\)', block)), EDITOR_IMPORTS)

    def test_native_service_has_its_own_switches(self):
        args = service_options(["demo.uproject", "session", "123", "--native-editor-pcm",
                                "--lazy-headers", "--full-debug"])
        self.assertTrue(args.native_editor_pcm and args.lazy_headers)
        self.assertFalse(args.fast_debug)
        environment = {}
        configure_service(args, environment)
        self.assertEqual(environment, {})
        ordinary = service_options(["demo.uproject", "session", "123"])
        self.assertFalse(ordinary.native_editor_pcm or ordinary.lazy_headers)

    def test_editor_service_rolls_back_a_failed_search_before_retry(self):
        search = NativeSearch()
        search.begin()
        search.cursors["D:"] = 6
        search.records["Core"] = "verified"
        binaries = SimpleNamespace(bytes_reused=11)
        project = self.root / "game.uproject"

        def request(job):
            native.run_editor_job(project, self.root, job, engine_dir=None, fast_debug=True,
                                  lazy_headers=True, search=search, binaries=binaries)
            return json.loads((self.root / (job + ".json")).read_bytes())

        def fail(*args, **options):
            self.assertIs(options["search"], search)
            self.assertIs(options["binaries"], binaries)
            self.assertTrue(options["lazy_headers"])
            search.begin()
            search.cursors["D:"] = 12
            search.records["Core"] = "partial"
            binaries.bytes_reused += 17
            raise ValueError("module generation failed")

        with patch.object(native, "prepare", side_effect=fail):
            failed = request("a" * 32)
        self.assertEqual(failed["error"], "module generation failed")
        self.assertEqual(failed["job"], "a" * 32)
        self.assertIn("bytes_reused=17 ", failed["summary"])
        self.assertNotIn("arguments", failed)
        self.assertEqual(search.cursors, {"D:": 6})
        self.assertEqual(search.records, {"Core": "verified"})
        with patch.object(native, "prepare", return_value={"arguments": ["-Dnew"]}):
            retry = request("b" * 32)
        self.assertNotIn("error", retry)
        self.assertEqual(retry["job"], "b" * 32)
        self.assertIn("bytes_reused=0 ", retry["summary"])
        self.assertEqual(retry["arguments"], ["-Dnew"])

    def test_fixed_surface_needs_no_scripts_directory(self):
        row = resolve_surface(self.build, self.node, self.index)["EditorSurface"]
        self.assertEqual(row["modules"], list(dict.fromkeys(owner for owner, _ in SURFACE)))
        self.assertEqual(row["matches"], list(self.headers.values()))
        self.assertFalse((self.root / "Scripts").exists())

    def test_arbitrary_source_cannot_skip_discovery(self):
        self.src.write_bytes(SOURCE + b'#include "Project.h"\n')
        with self.assertRaisesRegex(ValueError, "surface changed"):
            resolve_surface(self.build, self.node, self.index)

    def test_quoted_header_shadowing_is_rejected(self):
        (self.root / "CoreMinimal.h").touch()
        with self.assertRaisesRegex(ValueError, "shadowed"):
            resolve_surface(self.build, self.node, self.index)

    def test_reject_wrong_owner_and_moved_module(self):
        first = next(iter(self.headers))
        self.headers[first]["module"] = "Json"
        with self.assertRaisesRegex(ValueError, "shadowed"):
            resolve_surface(self.build, self.node, self.index)
        self.headers[first]["module"] = "Core"
        self.index.modules["Core"]["Directory"] = self.root / "Other"
        with self.assertRaisesRegex(ValueError, "shadowed"):
            resolve_surface(self.build, self.node, self.index)

    def test_public_headers_defines_and_libraries_are_all_required(self):
        validate_context(self.context())
        for missing in (str(self.public["UMG"]), "-DUMG_API=DLLIMPORT", str(self.libs["UMG"])):
            with self.subTest(missing=missing):
                ctx = self.context()
                ctx["libraries" if missing.endswith(".lib") else "arguments"].remove(missing)
                with self.assertRaisesRegex(ValueError, "UMG"):
                    validate_context(ctx)

    def test_reject_pch_and_implicit_writers(self):
        for extra in ("-include-pch", "-fmodules-cache-path=side", "-fimplicit-modules"):
            ctx = self.context()
            ctx["arguments"].append(extra)
            with self.assertRaisesRegex(ValueError, "read-only"):
                validate_context(ctx)
        for missing in ("-fno-implicit-modules", "-fno-implicit-module-maps"):
            ctx = self.context()
            ctx["arguments"].remove(missing)
            with self.assertRaisesRegex(ValueError, "read-only"):
                validate_context(ctx)

    def test_unbound_or_missing_pcm_is_an_error(self):
        ctx = self.context()
        ctx["arguments"] = self.args + ["-fno-implicit-modules"]
        with self.assertRaisesRegex(ValueError, "Unbound"):
            validate_context(ctx)
        ctx = self.context()
        ctx["pcm"] = [str(self.root / "absent.pcm")]
        with self.assertRaisesRegex(ValueError, "missing"):
            validate_context(ctx)
        with self.assertRaisesRegex(ValueError, "No native"):
            validate_context(None)

    def test_one_map_selected_and_no_implicit_cache(self):
        for name, files in (("small", ["UEOther"]), ("large", ["UECore", "UESlate"])):
            f = self.root / (name + ".json")
            f.write_text(json.dumps(dict(arguments=["-D" + name, "-fmodules-cache-path=scratch"],
                                         pcm=[str(self.root / (n + "-test.pcm")) for n in files])))
            self.build.file_contexts[name] = f
        ctx = notebook_context(self.build, [dict(id=n) for n in ("small", "large")],
                               dict(libraries=[self.libs["Core"], "user.lib"]))
        self.assertEqual(ctx["libraries"], [str(self.libs["Core"])])
        self.assertEqual(ctx["arguments"][0], "-Dlarge")
        self.assertIn("-fno-implicit-modules", ctx["arguments"])
        self.assertFalse(any("scratch" in s or "Other" in s or "small" in s for s in ctx["arguments"]))
        self.assertEqual(sum(s.startswith("-fmodule-file=") for s in ctx["arguments"]), 2)
        self.assertIsNone(notebook_context(self.build, [dict(id="unknown")], {}))
