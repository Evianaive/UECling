"""Header-graph discovery, projection and Windows Worker checks."""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from AnalyzeHeaderModules import editor_bundle, generate, public_roots, scan_arguments
from HeaderModuleGraph import IncludeGraph, components, make_plan
from ScriptPcm import _visible_pins


class GraphTests(unittest.TestCase):
    def setUp(self):
        self.folder = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.target = dict(Name="GameEditor", Platform="Win64", Configuration="Development",
                           Modules={}, Binaries=[])
        self.a = self.public("Zebra", "A.h")
        self.b = self.public("Bar", "B.h")
        self.c = self.public("Other", "C.h")
        self.x = self.public("Zebra", "Extra.h")
        self.hidden = self.folder / "Zebra/Private/Local.h"
        self.hidden.parent.mkdir()
        self.hidden.write_text("#pragma once\n")
        self.graph = IncludeGraph()

    def public(self, owner, file):
        directory = self.folder / owner
        root = directory / "Public"
        root.mkdir(parents=True, exist_ok=True)
        self.target["Modules"][owner] = dict(Type="CPlusPlus", Directory=str(directory),
                                              PublicIncludePaths=[str(root)])
        header = root / file
        header.write_text("#pragma once\n")
        return header

    def test_iterative_long_chain_and_cycle(self):
        graph = {str(i): {str(i + 1)} for i in range(2400)}
        graph["2400"] = {"2399"}
        groups = components(graph)
        self.assertEqual(len(groups), 2400)
        self.assertIn(["2399", "2400"], groups)
        self.assertEqual(groups, components(dict(reversed(list(graph.items())))))

    def test_scan_strips_only_known_bindings_and_rejects_partial_dependencies(self):
        flags = ["clang", "-std=c++20", "-DWITH_EDITOR=1", "-Xclang", "-fms-compatibility",
                 "-I", str(self.folder), "-include", str(self.b)]
        request = [*flags, "-Xclang", "-fincremental-extensions", "-fmodules",
                   "-fmodule-map-file=old", "-fmodule-file=UEFake=f.pcm",
                   "-fno-implicit-modules", "-fsyntax-only", str(self.a)]
        self.assertEqual(scan_arguments(request), (flags, self.a))
        for bad in (["-include-pch", "a.pch"], ["-MG"], ["-o", "output"], ["-emit-llvm"]):
            with self.assertRaises(ValueError):
                scan_arguments(request[:-1] + bad + [str(self.a)])
        with self.assertRaises(ValueError):
            scan_arguments(["clang", "-c", str(self.a)])

    def test_projection_keeps_cycle_and_order_ignores_private_and_dormant(self):
        # The second A.h is the skipped return edge. It matters even though
        # the preprocessor didn't enter that file again.
        self.graph.add(f". {self.a}\n.. {self.hidden}\n... {self.b}\n.... {self.a}\n"
                       f".. {self.c}\n", "consumer.log")
        code, generated, info = generate(self.target, self.graph, self.folder, catalog=True)
        group, = info["active"]["modules"]
        self.assertEqual(info["analysis"]["cycles"], [["Bar", "Zebra"]])
        self.assertEqual(info["active"]["order"][group], ["Zebra", "Bar"])
        self.assertEqual(info["active"]["owner_to_pcm"], {"Bar": group, "Zebra": group})
        self.assertNotIn(self.hidden.as_posix(), code)
        self.assertIn(f'textual header "{self.c.as_posix()}" {{ size {self.c.stat().st_size} }}', code)
        self.assertIn(f'textual header "{self.x.as_posix()}"', code)
        self.assertNotIn("module UEBar {", code)
        self.assertNotIn("module UEOther {", code)
        self.assertEqual(generated[self.folder / (group + ".entry.h")],
                         f'#include "{self.a.as_posix()}"\n#include "{self.b.as_posix()}"\n')
        _, _, wider = generate(self.target, self.graph, self.folder, scope="observed")
        self.assertEqual(wider["imports"], {"Zebra": ["UEOther"]})
        self.assertEqual(wider["active"]["owner_to_pcm"]["Zebra"], group)
        self.assertEqual(wider["active"]["owner_to_pcm"]["Other"], "UEOther")
        self.assertIn(dict(source="Zebra", target="Bar", caller=self.hidden.as_posix(),
                           include=self.b.as_posix(), trace="consumer.log"), wider["active"]["edges"])

    def test_editor_action_owns_every_header_and_tracks_physical_modules(self):
        trace = self.folder / "includes.log"
        trace.write_text(f". {self.a}\n.. {self.b}\n... {self.a}\n.. {self.c}\n", encoding="utf-8")
        for scope, total in (("direct", 1), ("observed", 2)):
            root = self.folder / scope
            root.mkdir()
            outputs, info = editor_bundle(self.target, trace, root, scope=scope,
                                          header_sizes=True, win32_imports=False, preamble=None)
            self.assertEqual(set(outputs.values()), set((root / "graph").iterdir()))
            self.assertEqual(len(info["physical_modules"]), total)
            self.assertIn(["Bar", "Zebra"], info["active"]["cycles"])
            self.assertIn("size ", outputs["map"].read_text(encoding="utf-8"))
            self.assertEqual(any(k.endswith(".imports.h") for k in outputs), total == 2)
            with self.assertRaises(FileExistsError):
                editor_bundle(self.target, trace, root, scope=scope, header_sizes=True,
                              win32_imports=False, preamble=None)

    def test_component_projections_and_explicit_layout_are_separate(self):
        self.graph.add(f". {self.a}\n.. {self.b}\n... {self.a}\n. {self.c}\n", "first.log")
        code, _, info = generate(self.target, self.graph, self.folder, select=["Bar"], style="explicit")
        self.assertEqual(set(info["entries"]), {"Bar", "Zebra"})
        for n in ("Bar", "Zebra"):
            self.assertIn("explicit module UE" + n + " {", code)
        with self.assertRaises(ValueError):
            generate(self.target, self.graph, self.folder, select=["Typo"])

    def test_visits_through_skipped_and_textual_headers(self):
        self.graph.add(f". {self.a}\n.. {self.hidden}\n... {self.b}\n. {self.c}\n.. {self.hidden}\n", "x")
        plan = self.graph.plan({"A": [self.a], "B": [self.b], "C": [self.c]})
        self.assertEqual([(x["source"], x["target"]) for x in plan["edges"]], [("A", "B"), ("C", "B")])
        self.assertEqual(plan["cycles"], [])

    def test_implicit_inputs_need_a_prior_real_pin(self):
        pin = self.folder / "UEProvider-0.pcm"
        earlier = f"file:1:1: remark: importing module 'UEProvider' from '{pin}' [-Rmodule-import]\n"
        trace = (f". {self.a}\n.. {self.hidden}\n" + earlier +
                 f". {self.b}\n.. {self.hidden}\n.. {self.c}\n")
        self.graph.add(trace, "x")
        entries = {"A": [self.a], "B": [self.b], "C": [self.c]}
        visible = _visible_pins(entries, {"UEProvider": str(pin)}, trace)
        hidden = self.graph.pinned_dependencies(entries, visible, {"UEProvider": {self.c, self.hidden}})
        self.assertEqual(hidden, {"B": {"UEProvider": self.hidden.as_posix()}})
        self.assertEqual(self.graph.pinned_dependencies(entries, {}, {"UEProvider": {self.hidden}}), {})
        self.assertEqual(self.graph.pinned_dependencies(entries, visible, {"Other": {self.hidden}}), {})

    def test_dag_does_not_join_providers_and_first_header_imports_existing_dependencies(self):
        self.graph.add(f". {self.b}\n. {self.a}\n.. {self.b}\n. {self.x}\n", "one")
        code, files, info = generate(self.target, self.graph, self.folder)
        self.assertEqual(info["active"]["cycles"], [])
        self.assertEqual(info["imports"], {"Zebra": ["UEBar"]})
        self.assertLess(code.index("UEZebra.entry.h"), code.index(self.a.as_posix()))
        self.assertEqual(files[self.folder / "UEZebra.imports.h"], "#pragma clang module import UEBar\n")
        ordered = files[self.folder / "UEZebra.entry.h"]
        self.assertLess(ordered.index("UEZebra.imports.h"), ordered.index(self.a.as_posix()))
        self.assertLess(ordered.index(self.a.as_posix()), ordered.index(self.x.as_posix()))

    def test_invalid_graphs_and_traces_are_rejected(self):
        for trace in ("", f".. {self.a}\n", f". {self.a}\nfoo: error: cannot include",
                      ". relative.h\n"):
            with self.subTest(trace=trace), self.assertRaises(ValueError):
                IncludeGraph().add(trace, "invalid")
        for entries in ({"A": [self.a], "B": [self.a]}, {"A": []}, {"Bad-name": [self.a]}):
            with self.assertRaises(ValueError):
                self.graph.plan(entries)
        with self.assertRaises(ValueError):
            make_plan({"A": [self.a], "B": [self.b]}, [["A"]], "UE")
        with self.assertRaises(ValueError):
            make_plan({"A": [self.a]}, [["A"], ["A"]], "UE")
        self.target["Modules"]["Ambiguous"] = self.target["Modules"]["Bar"]
        with self.assertRaises(ValueError):
            public_roots(self.target)


if __name__ == "__main__":
    unittest.main()
