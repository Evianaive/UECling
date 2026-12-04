"""Compile an authored typed UECling script using an incremental project profile."""

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

from BuildIncremental import (
    DEP_TARGET,
    Build,
    affected_actions,
    canonical_json,
    digest,
    locked_cache,
    read_dependencies,
    validate_names,
)


GENERATOR = Path(__file__).with_name("GenerateTypedReflection.py")
DISCOVERY = GENERATOR.with_name("TypedReflectionDiscovery.py")
CLANG_DIAGNOSTIC = re.compile(r"^(.+?):(\d+)(?::(\d+))?: (fatal error|error|warning|note): (.+)$")
TOOL_DIAGNOSTIC = re.compile(r"^(?:clang(?:-\d+)?|lld-link): (fatal error|error|warning|note): (.+)$")
DISCOVERY_DIAGNOSTIC = re.compile(r"^Typed reflection generation failed: (.+?):(\d+): (.+)$")
DEPENDENCY_FLAGS = {"-M", "-MM", "-MD", "-MMD", "-MG", "-MP", "-MV", "-fmodule-file-deps", "-fno-module-file-deps"}
DEPENDENCY_PATH_FLAGS = ("-MF", "-MT", "-MQ", "-MJ")
SHA256 = re.compile(r"[0-9a-f]{64}")


def fingerprint(value):
    return hashlib.sha256(canonical_json(value).encode("utf-8")).hexdigest()


class TypedBuild(Build):
    def __init__(self, profile_path, profile):
        super().__init__(profile_path, profile)
        self.stage = "profile"
        self.logs = []
        self.built_actions = []
        self.generated_include = None

    def inventory(self, root):
        if root != self.generated_include:
            return super().inventory(root)
        # Only the driver-owned, generation-specific directory may be an include root in the cache.
        return fingerprint(sorted(path.name for path in root.iterdir()))

    def record_log(self, path):
        self.logs.append((self.stage, path))

    def run_worker(self, mode, response, log):
        self.record_log(log)
        return super().run_worker(mode, response, log)

    def action(self, name, key, build_outputs, source=None):
        def execute(destination):
            self.built_actions.append(name)
            return build_outputs(destination)

        return super().action(name, key, execute, source=source)

    def generate(self, declaration, implementation, pch):
        header = self.path(declaration["header"])
        user_includes = [self.path(path) for path in implementation.get("include_dirs", [])]
        system_includes = [self.path(path) for path in implementation.get("system_include_dirs", [])]
        roots = dict.fromkeys([header.parent, *user_includes, *system_includes])
        explicit = [header, Path(__file__).resolve(), GENERATOR.resolve(), DISCOVERY.resolve()]
        explicit.extend(self.path(path) for path in implementation.get("inputs", []))
        inputs = [*self.global_inputs, *explicit]
        if pch is not None:
            inputs.append(pch)
        flags = [
            "--no-default-config", "-nostdinc", "-fpch-validate-input-files-content",
            *implementation.get("arguments", []),
        ]
        for path in user_includes:
            flags.extend(["-I", path.as_posix()])
        for path in system_includes:
            flags.extend(["-isystem", path.as_posix()])
        if pch is not None:
            flags.extend(["-include-pch", pch.as_posix()])
        predefined = self.snapshot(inputs)
        key = {
            "directory": str(self.directory),
            "module": declaration["module"],
            "managed_load": True,
            "arguments": flags,
            "inventory": {str(path): self.inventory(path) for path in roots},
            "inputs": predefined,
        }

        def generate_outputs(destination):
            generated = destination / "generated"
            metadata = destination / "metadata.json"
            depfile = destination / "dependencies.d"
            arguments = destination / "arguments.json"
            arguments.write_text(json.dumps([
                *flags, "-MD", "-MV", "-fmodule-file-deps", "-MT", DEP_TARGET[:-1],
                "-MF", depfile.as_posix(),
            ]), encoding="utf-8")
            log = destination / "generator.log"
            self.record_log(log)
            with log.open("w", encoding="utf-8") as output:
                exit_code = subprocess.run([
                    sys.executable, "-B", str(GENERATOR.resolve()), "--managed-load",
                    "--worker", str(self.worker), "--arguments", str(arguments),
                    "--header", str(header), "--module", declaration["module"],
                    "--output", str(generated), "--metadata-output", str(metadata),
                ], cwd=self.directory, env=self.environment, stdout=output, stderr=subprocess.STDOUT).returncode
            if exit_code:
                raise ValueError(f"Typed reflection generator exited {exit_code}. See {log}")
            # The generator emits a temporary wrapper and bootstrap header beside its output.
            # Those files are removed when the real generated files are written.
            dependencies = {
                path for path in read_dependencies(depfile, self.directory)
                if not (
                    path.parent.parent == destination
                    and path.parent.name.startswith("UEClingTypedDiscovery-")
                )
            }
            if header not in dependencies:
                raise ValueError(f"Clang dependency list omitted authored header {header}")
            if any(digest(path) != predefined[str(path)] for path in explicit):
                raise ValueError(f"A typed reflection input changed while building {header}")
            return {
                "header": generated / (header.stem + ".generated.h"),
                "source": generated / (header.stem + ".generated.cpp"),
                "metadata": metadata,
            }, dependencies.union(inputs)

        return self.action(f'generate-{declaration["id"]}', key, generate_outputs, source=header)


def validate_profile(profile):
    declarations = profile["typed_headers"]
    links = profile["links"]
    objects = profile["objects"]
    if len(declarations) != 1 or len(links) != 1:
        raise ValueError("A managed profile requires exactly one typed header and one link target")
    declaration, = declarations
    link, = links
    validate_names([*objects, declaration], "object")
    validate_names(links, "link")
    object_names = {item["id"] for item in objects}
    consumers = declaration["objects"]
    if not isinstance(consumers, list) or not consumers or len(consumers) != len(set(consumers)):
        raise ValueError("The typed header requires an ordered, nonempty list of distinct object IDs")
    if not set(consumers).issubset(object_names):
        raise ValueError("Every typed header object must be a declared authored object")
    members = link["objects"]
    if (not isinstance(members, list) or len(members) != len(set(members))
            or not set(consumers).issubset(members) or declaration["id"] not in members):
        raise ValueError("The link must include the generated registration and its declared authored objects once")
    if not set(members).issubset(object_names | {declaration["id"]}):
        raise ValueError("The link names an undeclared object")
    return declaration, link, objects


def read_generated_metadata(path, header):
    metadata = json.loads(path.read_text(encoding="utf-8"))
    source = metadata["source"]
    defaults = metadata["defaults"]
    if (not isinstance(source["path"], str) or Path(source["path"]).resolve() != header
            or type(source["line"]) is not int or source["line"] < 1
            or not isinstance(defaults, dict)
            or any(type(value) is not int or not -2147483648 <= value <= 2147483647 for value in defaults.values())
            or not SHA256.fullmatch(metadata["compatibility_header_sha256"])
            or not SHA256.fullmatch(metadata["glue_abi_sha256"])):
        raise ValueError(f"Invalid typed reflection metadata in {path}")
    return metadata


def build_compatibility(build, profile, authored, header, generated, metadata):
    # Paths to compiled artifacts change as the action cache grows.
    outputs = {
        Path(path) for action in build.actions.values() for path in action["outputs"].values()
    }
    authored_sources = {}
    for node in authored:
        source = build.path(node["source"])
        if source.suffix.lower() in (".cpp", ".cc", ".cxx"):
            explicit = {build.path(path) for path in node.get("inputs", [])}
            if source not in explicit and source not in build.global_inputs:
                authored_sources[f'obj-{node["id"]}'] = source
    inputs = {
        Path(__file__).resolve(), GENERATOR.resolve(), DISCOVERY.resolve(),
        Path(__file__).with_name("BuildIncremental.py").resolve(),
    }
    for name, action in build.actions.items():
        # An authored source included by another action remains a compatibility input.
        inputs.update(
            path for value in action["inputs"]
            if (path := Path(value)) not in outputs and path != authored_sources.get(name)
        )
    input_hashes = build.snapshot(inputs)
    input_hashes[str(header)] = metadata["compatibility_header_sha256"]
    return fingerprint({
        "profile": profile,
        "inputs": input_hashes,
        "generated": {
            "header": build.file_hash(generated["header"]),
            "source": metadata["glue_abi_sha256"],
        },
    })


def database_flags(arguments):
    flags = []
    opaque_pch = False
    tokens = iter(arguments)
    for flag in tokens:
        if flag == "-include-pch":
            next(tokens, None)
            opaque_pch = True
        elif flag.startswith("-include-pch="):
            opaque_pch = True
        elif flag in DEPENDENCY_PATH_FLAGS or flag in ("-dependency-file", "-serialize-diagnostics"):
            next(tokens, None)
        elif (flag not in DEPENDENCY_FLAGS and not flag.startswith(DEPENDENCY_PATH_FLAGS)
              and not flag.startswith(("-dependency-file=", "-serialize-diagnostics="))):
            flags.append(flag)
    return flags, opaque_pch


def compile_database(build, authored, pch_layers):
    layers = {layer["id"]: layer for layer in pch_layers}
    commands = []
    omitted_pch = []
    for node in authored:
        lineage = []
        parent = node.get("pch")
        while parent:
            layer = layers[parent]
            lineage.append(layer)
            parent = layer.get("parent")
        lineage.reverse()

        arguments = ["clang++", "--no-default-config", "-nostdinc"]
        # clang processes a binary PCH before ordinary forced includes. The
        # language server reads the same PCH sources in parent-to-child order.
        for layer in lineage:
            arguments.extend(["-include", build.path(layer["source"]).as_posix()])
        flags, has_opaque_pch = database_flags(node.get("arguments", []))
        arguments.extend(flags)
        for field, flag in (("include_dirs", "-I"), ("system_include_dirs", "-isystem")):
            paths = dict.fromkeys(
                build.path(path) for entry in (node, *lineage) for path in entry.get(field, [])
            )
            for path in paths:
                arguments.extend([flag, path.as_posix()])

        source = build.path(node["source"]).as_posix()
        arguments.extend(["-x", "c++", "-c", source])
        commands.append({"directory": build.directory.as_posix(), "file": source, "arguments": arguments})
        if has_opaque_pch:
            omitted_pch.append(source)
    return commands, omitted_pch


def build_candidate(build, profile, profile_path, result, compile_commands=None):
    declaration, link, authored = validate_profile(profile)
    implementation = next(node for node in authored if node["id"] == declaration["objects"][0])
    header = build.path(declaration["header"])
    tracked = [profile_path, header, *(build.path(node["source"]) for node in authored)]
    source_snapshot = build.snapshot(tracked)
    authored_ids = set(declaration["objects"])
    with locked_cache(build.cache):
        build.stage = "pch"
        pch_layers = profile.get("pch_layers", [])
        layers = build.pch_layers(pch_layers)
        parent = layers[implementation["pch"]] if implementation.get("pch") else None
        build.stage = "generate"
        generated = build.generate(declaration, implementation, parent)
        metadata = read_generated_metadata(generated["metadata"], header)
        build.generated_include = generated["header"].parent
        include = str(build.generated_include)
        registration = {
            **implementation,
            "id": declaration["id"],
            "source": str(generated["source"]),
            "include_dirs": [include, str(header.parent), *implementation.get("include_dirs", [])],
        }
        authored_nodes = [
            {**node, "include_dirs": [include, *node.get("include_dirs", [])]}
            if node["id"] in authored_ids else node
            for node in authored
        ]

        build.stage = "compile"
        objects = build.objects([*authored_nodes, registration], layers)
        build.stage = "link"
        outputs = build.link(link, objects)
        links = {link["id"]: {kind: str(path) for kind, path in outputs.items()}}
        build.stage = "verify"
        if any(digest(Path(path)) != expected for path, expected in source_snapshot.items()):
            raise ValueError("An authored source or project profile changed during the build")
        compatibility = build_compatibility(build, profile, authored, header, generated, metadata)
        generation = fingerprint({"links": links, "dll": build.file_hash(outputs["dll"])})
        build.save_graph()
        if compile_commands is not None:
            try:
                commands, omitted_pch = compile_database(build, authored_nodes, pch_layers)
                text = json.dumps(commands, indent=2, ensure_ascii=False) + "\n"
                if not compile_commands.is_file() or compile_commands.read_bytes() != text.encode("utf-8"):
                    compile_commands.parent.mkdir(parents=True, exist_ok=True)
                    replace_json(compile_commands, text)
                result["compile_commands"] = str(compile_commands)
                for source in omitted_pch:
                    result["diagnostics"].append({
                        "stage": "compile_commands", "severity": "warning", "path": source,
                        "message": "IDE flags omit an opaque -include-pch argument; declare PCH sources in pch_layers for textual replay",
                    })
            except (OSError, ValueError, KeyError, TypeError) as error:
                result["diagnostics"].append({"stage": "compile_commands", "severity": "warning", "message": str(error)})
    result.update({
        "ok": True, "stage": "complete", "generation": generation, "compatibility": compatibility,
        "links": links, "graph": str(build.graph_path),
        "source": metadata["source"], "defaults": metadata["defaults"],
    })


def collect_diagnostics(build, result):
    for stage, log in build.logs:
        if not log.is_file():
            continue
        with log.open(encoding="utf-8", errors="replace") as contents:
            for line in contents:
                line = line.strip()
                diagnostic = {"stage": stage, "log": str(log)}
                if match := CLANG_DIAGNOSTIC.match(line):
                    path, row, column, severity, message = match.groups()
                    diagnostic.update(path=path, line=int(row), column=int(column or 0))
                elif match := TOOL_DIAGNOSTIC.match(line):
                    severity, message = match.groups()
                elif match := DISCOVERY_DIAGNOSTIC.match(line):
                    path, row, message = match.groups()
                    diagnostic.update(path=path, line=int(row))
                    severity = "error"
                elif line.startswith("Typed reflection generation failed: "):
                    severity, message = "error", line
                else:
                    continue
                result["diagnostics"].append({**diagnostic, "severity": severity, "message": message})


def replace_json(path, text):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as file:
        file.write(text.encode("utf-8"))
        temporary = Path(file.name)
    try:
        temporary.replace(path)
    finally:
        temporary.unlink(missing_ok=True)


def write_result(path, result):
    text = json.dumps(result, indent=2, ensure_ascii=True) + "\n"
    if path is not None:
        replace_json(path, text)
    print(text, end="")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("profile", type=Path)
    cli.add_argument("--result", type=Path, help="write the same structured result to a UTF-8 JSON file")
    cli.add_argument("--compile-commands", type=Path, metavar="ABSOLUTE_PATH",
                     help="export authored compile commands after a successful build")
    modes = cli.add_mutually_exclusive_group()
    modes.add_argument("--dependencies", action="store_true", help="read the last successful build graph")
    modes.add_argument("--affected", type=Path, action="append", metavar="PATH",
                       help="query affected actions from the last successful graph, repeat for more paths")
    args = cli.parse_args()
    profile_path = args.profile.resolve()
    if args.result is not None and args.result.resolve() == profile_path:
        cli.error("the result path cannot overwrite the project profile")
    compile_commands = args.compile_commands
    if compile_commands is not None:
        if not compile_commands.is_absolute() or compile_commands.suffix.lower() != ".json":
            cli.error("--compile-commands requires an absolute JSON path")
        if args.dependencies or args.affected:
            cli.error("--compile-commands requires a build")
        compile_commands = compile_commands.resolve()
        if compile_commands in (profile_path, args.result.resolve() if args.result is not None else None):
            cli.error("the compilation database, project profile and result must have distinct paths")
    result = {"version": 1, "ok": False, "stage": "profile", "generation": None,
              "compatibility": None, "links": {}, "graph": None, "diagnostics": []}
    build = None
    try:
        if sys.version_info < (3, 12):
            raise ValueError("BuildTypedScripts requires Python 3.12 or newer")
        profile = json.loads(profile_path.read_text(encoding="utf-8-sig"))
        build = TypedBuild(profile_path, profile)
        if args.dependencies or args.affected:
            build.stage = "query"
            graph = build.load_graph()
            payload = affected_actions(graph, args.affected) if args.affected else graph
            result.update(ok=True, stage="query", graph=str(build.graph_path), **payload)
        else:
            build_candidate(build, profile, profile_path, result, compile_commands)
    except (OSError, ValueError, TypeError, KeyError) as error:
        result["stage"] = build.stage if build is not None else "profile"
        result["diagnostics"].append({"stage": result["stage"], "severity": "error", "message": str(error)})
    if build is not None:
        collect_diagnostics(build, result)
        result["built_actions"] = build.built_actions
        result["logs"] = [{"stage": stage, "path": str(path)} for stage, path in build.logs]
        if build.graph_path.is_file():
            result["graph"] = str(build.graph_path)
    write_result(args.result, result)
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
