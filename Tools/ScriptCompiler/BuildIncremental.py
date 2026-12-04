"""Build a plan with the Win64 UEClingScriptCompiler and a private local cache."""

import argparse
from collections import defaultdict, deque
from contextlib import contextmanager
import hashlib
import json
import msvcrt
import os
from pathlib import Path
import re
import subprocess
import sys
import uuid


DEP_TARGET = "UEClingDependencies:"
CACHE_FORMAT = 1
GRAPH_FORMAT = 1
NAME_PATTERN = re.compile(r"[a-zA-Z0-9_-]+")
DEP_TOKEN = re.compile(r'\s*(?:"([^"\n]+)"|([^\s"]+))(?=\s|$)')


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def canonical_json(value):
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":"))


def write_json(path, value):
    temporary = path.with_suffix(".tmp")
    temporary.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")
    temporary.replace(path)


def clang_argument(value):
    return '"' + value.replace("\\", "\\\\").replace('"', '\\"') + '"'


def read_dependencies(path, directory):
    line = path.read_text(encoding="utf-8").replace("\\\n", " ").strip()
    if not line.startswith(DEP_TARGET):
        raise ValueError(f"Unexpected Clang dependency target in {path}")
    position = len(DEP_TARGET)
    paths = set()
    while position < len(line):
        match = DEP_TOKEN.match(line, position)
        if not match:
            raise ValueError(f"Malformed Clang dependency list in {path}")
        paths.add((directory / (match[1] or match[2])).resolve())
        position = match.end()
    return paths


@contextmanager
def locked_cache(cache):
    cache.mkdir(parents=True, exist_ok=True)
    with (cache / "build.lock").open("a+b") as stream:
        stream.seek(0)
        try:
            msvcrt.locking(stream.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError as error:
            raise ValueError(f"Another process is building in {cache}") from error
        try:
            yield
        finally:
            stream.seek(0)
            msvcrt.locking(stream.fileno(), msvcrt.LK_UNLCK, 1)


class Build:
    def __init__(self, plan_path, plan):
        if plan["version"] != 1:
            raise ValueError("Expected build plan version 1")
        self.directory = (plan_path.parent / plan.get("directory", ".")).resolve(strict=True)
        self.cache = self.path(plan["cache"])
        if self.directory.is_relative_to(self.cache):
            raise ValueError("The cache cannot contain the build directory")
        plan_id = hashlib.sha256(os.path.normcase(str(plan_path)).encode("utf-8")).hexdigest()
        self.graph_path = self.cache / "graphs" / f"{plan_id}.json"
        self.worker = self.path(plan["worker"])
        self.global_inputs = [self.worker, self.worker.with_name("clangCppInterOp.dll")]
        self.global_inputs.extend(self.path(path) for path in plan.get("inputs", []))
        self.hashes = {}
        self.inventories = {}
        self.actions = {}
        self.environment = os.environ.copy()
        for variable in (
            "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH",
            "INCLUDE", "LIB", "LIBPATH", "CL", "_CL_",
            "CPPINTEROP_EXPERIMENT_TRACE_DIR", "CPPINTEROP_EXTRA_INTERPRETER_ARGS",
        ):
            self.environment.pop(variable, None)

    def path(self, name):
        return (self.directory / name).resolve()

    def file_hash(self, path):
        if path not in self.hashes:
            self.hashes[path] = digest(path)
        return self.hashes[path]

    def inventory(self, root):
        if root in self.inventories:
            return self.inventories[root]
        if not root.is_dir() or root.is_relative_to(self.cache):
            raise ValueError(f"Invalid include directory: {root}")
        paths = []

        def raise_walk_error(error):
            raise error

        for parent, directories, files in os.walk(root, onerror=raise_walk_error):
            parent = Path(parent)
            if self.cache.parent == parent and self.cache.name in directories:
                directories.remove(self.cache.name)
            for name in directories:
                directory = parent / name
                if directory.is_symlink() or directory.is_junction():
                    raise ValueError(f"Use a real directory for include search: {directory}")
            paths.extend(
                ((parent / name).relative_to(root).as_posix(),
                 str((parent / name).resolve()) if (parent / name).is_symlink() else "")
                for name in files
            )
        identity = hashlib.sha256(canonical_json(sorted(paths)).encode("utf-8")).hexdigest()
        self.inventories[root] = identity
        return identity

    def snapshot(self, paths):
        return {str(path): self.file_hash(path) for path in sorted(set(paths))}

    def unchanged(self, previous):
        try:
            return self.snapshot(Path(path) for path in previous) == previous
        except (FileNotFoundError, IsADirectoryError, NotADirectoryError):
            return False

    def run_worker(self, mode, response, log):
        with log.open("w", encoding="utf-8") as output:
            result = subprocess.run(
                [str(self.worker), mode, str(response)], cwd=self.directory,
                env=self.environment, stdout=output, stderr=subprocess.STDOUT, check=False,
            )
        if result.returncode:
            raise ValueError(f"Worker exited {result.returncode}. See {log}")

    def action(self, name, key, build_outputs, source=None):
        if not NAME_PATTERN.fullmatch(name):
            raise ValueError(f"Invalid build action name: {name}")
        action = self.cache / name
        action.mkdir(exist_ok=True)
        index = action / "current.json"
        key_digest = hashlib.sha256(canonical_json(key).encode("utf-8")).hexdigest()
        try:
            previous = json.loads(index.read_text(encoding="utf-8"))
        except (FileNotFoundError, json.JSONDecodeError):
            previous = {}
        if (isinstance(previous, dict) and previous.get("format") == CACHE_FORMAT
                and previous.get("key") == key_digest
                and all(isinstance(previous.get(field), dict) and previous[field]
                        for field in ("inputs", "outputs", "paths"))
                and self.unchanged(previous["inputs"]) and self.unchanged(previous["outputs"])):
            record = previous
            print(f"reused {name}", file=sys.stderr)
        else:
            destination = action / uuid.uuid4().hex
            destination.mkdir()
            outputs, dependencies = build_outputs(destination)
            record = {
                "format": CACHE_FORMAT, "key": key_digest, "inputs": self.snapshot(dependencies),
                "outputs": self.snapshot(outputs.values()),
                "paths": {kind: str(path) for kind, path in outputs.items()},
            }
            write_json(index, record)
            print(f"built {name}", file=sys.stderr)

        self.actions[name] = {
            "source": str(source) if source is not None else None,
            "inputs": list(record["inputs"]),
            "outputs": record["paths"],
        }
        return {kind: Path(path) for kind, path in record["paths"].items()}

    def compile(self, node, parent, suffix):
        source = self.path(node["source"])
        user_includes = [self.path(path) for path in node.get("include_dirs", [])]
        system_includes = [self.path(path) for path in node.get("system_include_dirs", [])]
        roots = dict.fromkeys([source.parent, *user_includes, *system_includes])
        local_inputs = [source, *(self.path(path) for path in node.get("inputs", []))]
        dependencies = [*self.global_inputs, *local_inputs]
        if parent:
            dependencies.append(parent)
        predefined = self.snapshot(dependencies)
        key = {
            "directory": str(self.directory), "arguments": node.get("arguments", []),
            "include_dirs": list(map(str, user_includes)),
            "system_include_dirs": list(map(str, system_includes)),
            "inventory": {str(root): self.inventory(root) for root in roots},
            "inputs": predefined,
        }

        def compile_action(destination):
            output = destination / f'{node["id"]}.{suffix}'
            depfile = destination / "dependencies.d"
            response = destination / "compile.rsp"
            language = "c++-header" if suffix == "pch" else "c++"
            arguments = [
                "clang", "--no-default-config", "-nostdinc", "-fpch-validate-input-files-content",
                *key["arguments"],
            ]
            for include in user_includes:
                arguments.extend(["-I", include.as_posix()])
            for include in system_includes:
                arguments.extend(["-isystem", include.as_posix()])
            if parent:
                arguments.extend(["-include-pch", parent.as_posix()])
            if suffix == "obj":
                arguments.append("-c")
            arguments.extend([
                "-x", language, "-MD", "-MV", "-fmodule-file-deps", "-MT", DEP_TARGET[:-1],
                "-MF", depfile.as_posix(), "-o", output.as_posix(), source.as_posix(),
            ])
            response.write_text("\n".join(map(clang_argument, arguments)) + "\n", encoding="utf-8")
            self.run_worker("--compile-only", response, destination / "worker.log")
            discovered = read_dependencies(depfile, self.directory)
            if source not in discovered:
                raise ValueError(f"Clang dependency list omitted {source}")
            if any(digest(path) != predefined[str(path)] for path in local_inputs):
                raise ValueError(f"A compiler input changed while building {source}")
            return {suffix: output}, discovered.union(dependencies)

        return self.action(f'{suffix}-{node["id"]}', key, compile_action, source=source)[suffix]

    def pch_layers(self, nodes):
        layers = {}
        validate_names(nodes, "PCH layer")
        for node in nodes:
            parent = layers[node["parent"]] if node.get("parent") else None
            layers[node["id"]] = self.compile(node, parent, "pch")
        return layers

    def objects(self, nodes, layers):
        validate_names(nodes, "object")
        return {
            node["id"]: self.compile(node, layers[node["pch"]] if node.get("pch") else None, "obj")
            for node in nodes
        }

    def link(self, node, objects):
        members = [objects[name] for name in node["objects"]]
        if not members:
            raise ValueError(f'Link {node["id"]} needs at least one object')
        libraries = [self.path(path) for path in node.get("libraries", [])]
        arguments = node.get("arguments", [])
        managed_options = {"out", "pdb", "libpath", "defaultlib", "implib", "lib"}
        for argument in arguments:
            option = argument.lstrip("-/").split(":", 1)[0].lower()
            if not argument.startswith(("/", "-")) or option in managed_options:
                raise ValueError(f"Use explicit build plan inputs for linker argument: {argument}")
        dependencies = [
            *self.global_inputs, *members, *libraries,
            *(self.path(path) for path in node.get("inputs", [])),
        ]
        key = {
            "directory": str(self.directory), "arguments": arguments,
            "members": list(map(str, members)), "libraries": list(map(str, libraries)),
            "inputs": self.snapshot(dependencies),
        }

        def link_action(destination):
            dll = destination / f'{node["id"]}.dll'
            pdb = dll.with_suffix(".pdb")
            response = destination / "link.rsp"
            flags = [
                "/NOLOGO", "/DLL", "/MACHINE:X64", "/DEBUG:FULL", "/NODEFAULTLIB", "/LLDIGNOREENV",
                "/INCREMENTAL:NO", "/MANIFEST:NO", "/PDBALTPATH:%_PDB%", *arguments,
                f"/OUT:{dll.as_posix()}", f"/PDB:{pdb.as_posix()}",
                *(path.as_posix() for path in [*members, *libraries]),
            ]
            response.write_text(subprocess.list2cmdline(flags) + "\n", encoding="utf-8")
            self.run_worker("--link", response, destination / "worker.log")
            return {"dll": dll, "pdb": pdb}, dependencies

        return self.action(f'link-{node["id"]}', key, link_action)

    def save_graph(self):
        dependents = defaultdict(list)
        for name, action in self.actions.items():
            for path in action["inputs"]:
                dependents[path].append(name)
        graph = {
            "version": GRAPH_FORMAT,
            "directory": str(self.directory),
            "actions": self.actions,
            "dependents": dependents,
        }
        self.graph_path.parent.mkdir(exist_ok=True)
        # Keep the graph of the preceding successful plan until all new actions finish.
        write_json(self.graph_path, graph)

    def load_graph(self):
        try:
            graph = json.loads(self.graph_path.read_text(encoding="utf-8"))
        except FileNotFoundError as error:
            raise ValueError("This plan has no successful build to query") from error
        if graph["version"] != GRAPH_FORMAT:
            raise ValueError("Unsupported dependency graph version. Run the build plan again")
        return graph


def affected_actions(graph, changed):
    directory = Path(graph["directory"])
    files = list(dict.fromkeys((directory / path).resolve() for path in changed))
    pending = deque(files)
    dependents = defaultdict(list)
    for path, names in graph["dependents"].items():
        dependents[Path(path)].extend(names)
    seen = set(files)
    causes = {}
    while pending:
        path = pending.popleft()
        for name in dependents.get(path, ()):
            if name in causes:
                continue
            causes[name] = str(path)
            for output in graph["actions"][name]["outputs"].values():
                output_path = Path(output)
                if output_path not in seen:
                    seen.add(output_path)
                    pending.append(output_path)
    return {
        "changed": list(map(str, files)),
        "actions": {
            name: {"via": causes[name], "source": action["source"]}
            for name, action in graph["actions"].items() if name in causes
        },
    }


def validate_names(nodes, label):
    names = [node["id"] for node in nodes]
    if any(not NAME_PATTERN.fullmatch(name) for name in names):
        raise ValueError(f"Invalid {label} id. Use only letters, digits, hyphens and underscores")
    if len({name.lower() for name in names}) != len(names):
        raise ValueError(f"Duplicate {label} id")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("plan", type=Path)
    queries = parser.add_mutually_exclusive_group()
    queries.add_argument("--dependencies", action="store_true", help="show the last successful plan's graph")
    queries.add_argument("--affected", type=Path, action="append", metavar="PATH",
                         help="show actions that depend on a changed path (repeat for more paths)")
    args = parser.parse_args()
    plan_path = args.plan.resolve()
    try:
        plan = json.loads(plan_path.read_text(encoding="utf-8-sig"))
        build = Build(plan_path, plan)
        if args.dependencies or args.affected:
            graph = build.load_graph()
            print(json.dumps(affected_actions(graph, args.affected) if args.affected else graph, indent=2))
            return
        link_nodes = plan.get("links", [])
        validate_names(link_nodes, "link")
        with locked_cache(build.cache):
            layers = build.pch_layers(plan.get("pch_layers", []))
            objects = build.objects(plan.get("objects", []), layers)
            links = {node["id"]: build.link(node, objects) for node in link_nodes}
            build.save_graph()
        print(json.dumps({
            "pch_layers": {name: str(path) for name, path in layers.items()},
            "objects": {name: str(path) for name, path in objects.items()},
            "links": {name: {kind: str(path) for kind, path in outputs.items()}
                      for name, outputs in links.items()},
        }, indent=2))
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
