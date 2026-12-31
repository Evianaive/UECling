"""Compile an authored typed UECling script using an incremental project profile."""

import argparse
from contextlib import nullcontext
from copy import deepcopy
from functools import lru_cache
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

import PropertyReload

from BuildIncremental import (
    DEP_TARGET,
    Build,
    affected_actions,
    canonical_json,
    compiler_arguments,
    configure_dynamic_crt,
    configure_ue_layout,
    dependency_names,
    digest,
    initialize_caches,
    locked_cache,
    module_flags,
    pcm_root as module_root,
    prepare_file_inputs,
    read_dependencies,
    readonly_module_args,
    notebook_context,
    replace_file,
    save_caches,
    untracked_file_arguments,
    validate_names,
    write_response,
)


GENERATOR = Path(__file__).with_name("GenerateTypedReflection.py")
DISCOVERY = GENERATOR.with_name("TypedReflectionDiscovery.py")
CLANG_DIAGNOSTIC = re.compile(r"^(.+?):(\d+)(?::(\d+))?: (fatal error|error|warning|note): (.+)$")
TOOL_DIAGNOSTIC = re.compile(r"^(?:clang(?:-\d+)?|lld-link): (fatal error|error|warning|note): (.+)$")
LLD_REFERENCE = re.compile(r"^>>>\s+referenced by (.+?\.(?:cpp|cc|cxx|h|hpp|inl|inc)):(\d+)(?::(\d+))?$", re.I)
UHT_DIAGNOSTIC = re.compile(r"^(.+?)\((\d+)(?:,(\d+))?\)\s*:\s*(error|warning):\s*(.+)$", re.I)
DISCOVERY_DIAGNOSTIC = re.compile(r"^Typed reflection generation failed: (.+?):(\d+): (.+)$")
DEPENDENCY_FLAGS = {"-M", "-MM", "-MD", "-MMD", "-MG", "-MP", "-MV", "-fmodule-file-deps", "-fno-module-file-deps"}
DEPENDENCY_PATH_FLAGS = ("-MF", "-MT", "-MQ", "-MJ")
SHA256 = re.compile(r"[0-9a-f]{64}")


def fingerprint(value):
    return hashlib.sha256(canonical_json(value).encode("utf-8")).hexdigest()


@lru_cache(maxsize=16384)
def _script_input(name, roots):
    # Lexical containment only, identical to the original pathlib check.
    # Never cache an inventory, a resolved symlink or a file digest here.
    path = Path(name)
    return any(path.is_relative_to(root) for root in roots)


class TypedBuild(Build):
    def __init__(self, profile_path, profile):
        super().__init__(profile_path, profile, None, lambda s: print(s, file=sys.stderr))
        self.stage = "profile"
        self.logs = []
        self.built_actions = []
        self.generated_include = None
        self.script_header_root = None
        self.script_owner_root = None
        self.registration_directory = None
        self.package_version_directory = None
        self.registration_header_roots = ()
        self.registration_parts = []
        self.registration_sources = {}
        self.batch_reflection = False
        self.native_uht_headers = {}

    def inputs_changed(self, snapshot):
        # The final check must still read the live exports. Compare their
        # complete bytes with the exact snapshot used to select UE modules.
        for name, expected in snapshot.items():
            if name in self.target_exports:
                if Path(name).read_bytes() != self.target_exports[name]:
                    return True
            elif digest(Path(name)) != expected:
                return True
        if self.native_uht_headers:
            from NativeUht import native_matches
            if not native_matches(self, self.native_uht_headers):
                raise ValueError("A native UHT header changed during the build")
        return False

    def inventory(self, root):
        if root in self.inventories:
            return self.inventories[root]
        if root not in (self.generated_include, self.registration_directory, self.package_version_directory):
            return super().inventory(root)
        # Only the driver-owned generated directories belong here.
        return fingerprint(sorted(path.name for path in root.iterdir()))

    def record_log(self, path):
        self.logs.append((self.stage, path))

    def run_worker(self, mode, response, log):
        self.record_log(log)
        return super().run_worker(mode, response, log)

    def action(self, name, key, build_outputs, source=None):
        if name.startswith(("include-scan-", "native-map-")):
            return super().action(name, key, build_outputs)

        def execute(destination):
            self.built_actions.append(name)
            return build_outputs(destination)

        return super().action(name, key, execute, source=source)

    def preview(self, declaration, header):
        from GenerateTypedReflection import generated_header
        from TypedReflectionDiscovery import header_preview, DiscoveryError
        try:
            scans = header_preview(header)
        except DiscoveryError:
            # The regular generator supplies file and line diagnostics.
            return None
        if not scans:
            return None
        return self.publish_header(declaration, header, generated_header(scans, declaration["module"]))

    def publish_header(self, declaration, header, text):
        return self.publish_headers(declaration, [(header, text)])

    def publish_registration(self, generated, headers):
        """Keep stable source paths within one locked script header set."""
        from GenerateTypedReflection import replace_if_changed
        folder = self.cache / "typed-registration" / self.generated_include.name
        folder.mkdir(parents=True, exist_ok=True)
        paths = [folder / "Package.cpp", *(folder / (h.stem + ".generated.cpp") for h in headers)]
        if len(set(paths)) != len(paths) or any(p not in paths for p in folder.iterdir()):
            raise ValueError(f"Unexpected file in generated registration directory: {folder}")
        pairs = [(path, generated["source" if not i else f"part{i-1}"]) for i, path in enumerate(paths)]
        if "package_version" in generated:
            # A new UHT job has a new UUID, even for a comment-only edit.
            # Keep the tiny data TU stable too, outside script lookup roots.
            self.package_version_directory = self.cache / "typed-version" / self.generated_include.name
            self.package_version_directory.mkdir(parents=True, exist_ok=True)
            version = self.package_version_directory / "PackageVersion.cpp"
            if any(p != version for p in self.package_version_directory.iterdir()):
                raise ValueError("Unexpected input in generated package version directory")
            pairs.append((version, generated["package_version"]))
        for path, original in pairs:
            text = original.read_bytes()
            expected = self.file_hash(original)
            if hashlib.sha256(text).hexdigest() != expected:
                raise ValueError(f"Generated registration changed during publication: {original}")
            replace_if_changed(path, text.decode("utf-8"))
            self.registration_sources[str(path)] = expected
        return paths

    def consumer_modules(self, module_map, key, arguments):
        # Only isolate maps whose native probe consumed no script headers.
        # Compile an actual native TU without either script search path.
        # Script consumers still see the original arguments and inventories.
        names = self.native_module_sets.get(module_map)
        if (not names or not self.script_header_root or not key["include_dirs"]
                or Path(key["include_dirs"][0]) != self.script_header_root
                or any(not re.fullmatch(r"UE[A-Za-z_][A-Za-z_0-9]*", name) for name in names)):
            return super().consumer_modules(module_map, key, arguments)
        quotes = key.get("script_quotes", [])
        flags = iter(key["arguments"])
        kept = []
        for flag in flags:
            if flag == "-iquote" and quotes:
                folder = next(flags, "")
                if str(Path(folder)) not in quotes:
                    kept.extend([flag, folder])
            else:
                kept.append(flag)
        includes = key["include_dirs"][1:]
        # script_includes may also add the registration owner's folder to
        # cross-directory TUs. Only isolate this implicit -I if the native
        # trace already proved that it read nothing under Scripts. Authored
        # TUs and discovery still get the complete, ordered search list.
        if (self.script_owner_root and includes and Path(includes[0]) == self.script_owner_root
                and any(self.script_owner_root.is_relative_to(root) for root in quotes)):
            includes = includes[1:]
        native = dict(key, include_dirs=includes, native_modules=names,
                      arguments=kept, script_quotes=[])
        options = compiler_arguments(native)
        try:
            with self.header_modules(module_map, native, options) as inputs:
                if not inputs:
                    option, = (a for a in options if a.startswith("-fmodules-cache-path="))
                    folder = Path(option.split("=", 1)[1])
                    if folder.parent.parent != module_root(self) or not re.fullmatch("[0-9a-f]{32}", folder.name):
                        raise ValueError("Unexpected path for the native PCM generation")
                    folder.mkdir()
                    source = folder / "native.cpp"
                    source.write_text("".join(f"#pragma clang module import {name}\n" for name in names),
                                      encoding="utf-8")
                    response = folder / "native.rsp"
                    write_response(response, [*options, "-x", "c++", "-fsyntax-only", source.as_posix()])
                    self.report("Preparing native PCM without script generated headers: " + ", ".join(names))
                    self.run_worker("--compile-only", response, folder / "native.log")
                    files = folder.rglob("*.pcm")
                else:
                    files = (Path(path) for path in inputs if path.endswith(".pcm"))
                if sorted(p.stem.split("-", 1)[0] for p in files) != sorted(names):
                    raise ValueError("Incomplete native module set")
            private_roots = (self.script_header_root, *quotes)
            if any(_script_input(path, private_roots) for path in inputs):
                raise ValueError("A native module unexpectedly used a script-only header")
        except ValueError as error:
            # Never offer a partial native set to a consumer. Keep the
            # established implicit path for incompatible include graphs.
            self.native_module_sets[module_map] = ()
            self.report(f"Using the script-specific module cache for {module_map}: {error}")
            return super().consumer_modules(module_map, key, arguments)
        arguments.extend(readonly_module_args(module_flags(module_map), inputs))
        return nullcontext(inputs)

    def publish_headers(self, declaration, headers):
        from GenerateTypedReflection import replace_if_changed
        # This single search root is updated atomically under locked_cache.
        # Moving GENERATED_BODY changes the file, not its search path. Scans
        # and objects that read it still check its digest. Each generator
        # action also retains its own copy alongside the emitted registration.
        # A removed header must never be found via a stale generated file.
        # Different header sets have different folders, with one stable path
        # for every edit within a set.
        folder = self.cache / "typed-current" / fingerprint([*(str(p) for p, _ in headers), declaration["module"]])
        folder.mkdir(parents=True, exist_ok=True)
        includes = [folder / (p.stem + ".generated.h") for p, _ in headers]
        if len(set(includes)) != len(headers) or any(item not in includes for item in folder.iterdir()):
            raise ValueError(f"Unexpected file in generated include directory: {folder}")
        for include, (_, text) in zip(includes, headers):
            replace_if_changed(include, text)
        self.generated_include = folder
        return includes[0]

    def generate(self, declaration, implementation, pch, modules=None, preview=None):
        header = self.path(declaration["header"])
        if modules and not preview:
            from ResolveUeModules import target_index
            index = target_index(self, modules)
            index.add_engine_source(implementation)
        user_includes = [self.path(path) for path in implementation.get("include_dirs", [])]
        system_includes = [self.path(path) for path in implementation.get("system_include_dirs", [])]
        quotes = self.script_quote_roots(implementation.get("arguments", []))
        roots = dict.fromkeys([header.parent, *quotes, *user_includes, *system_includes])
        explicit = [header, Path(__file__).resolve(), GENERATOR.resolve(), DISCOVERY.resolve(),
                    Path(PropertyReload.__file__).resolve()]
        module_map = self.path(implementation["header_module_map"]) if preview and implementation.get("header_module_map") else None
        if module_map:
            explicit.append(module_map)
            roots.update(dict.fromkeys(self.module_header_roots.get(module_map, ())))
        if modules:
            explicit.extend([self.path(modules["ubt"]), self.path(modules["uht"]),
                             GENERATOR.with_name("ResolveUeModules.py").resolve()])
        explicit.extend(self.path(path) for path in implementation.get("inputs", []))
        inputs = [*self.global_inputs, *explicit]
        if pch is not None:
            inputs.append(pch)

        def reflection_flags(node):
            flags = ["--no-default-config", "-nostdinc", "-fpch-validate-input-files-content"]
            flags.extend(a for a in node.get("arguments", []) if module_map or a != "-gmodules")
            for field, option in (("include_dirs", "-I"), ("system_include_dirs", "-isystem")):
                for path in node.get(field, []):
                    flags.extend([option, self.path(path).as_posix()])
            if pch is not None:
                flags.extend(["-include-pch", pch.as_posix()])
            return flags

        predefined = self.snapshot(inputs)
        key = {
            "directory": str(self.directory),
            "module": declaration["module"],
            "managed_load": True,
            "typed_ast": self.batch_reflection,
            "preview": str(preview) if preview else None,
            "arguments": reflection_flags(implementation),
            "inventory": {str(path): self.inventory(path) for path in roots},
            "inputs": predefined,
        }

        # With no preview, later -MG discovery can extend the search
        # roots after the action key was constructed. Treat this like
        # file inputs introduced by a raw driver option.
        if (modules and not preview) or untracked_file_arguments(
                implementation.get("arguments", ()), quote_roots=quotes):
            key["untracked_search"] = True

        def generate_outputs(destination):
            node = implementation
            if modules and not preview:
                # The authored declaration can itself introduce a UE header.
                # Clang -MG sees the future generated header as missing too.
                from ResolveUeModules import scan_entries
                node = deepcopy(implementation)
                node["source"] = str(header)
                scan = scan_entries(self, node, destination, False, write_response, dependency_names)
                pending = dict.fromkeys(name for name in dependency_names(scan["dependencies"])
                                        if not Path(name).is_absolute() and name != header.stem + ".generated.h")
                index.expand(node, [index.owner(name)["module"] for name in pending])
            generated = destination / "generated"
            metadata = destination / "metadata.json"
            depfile = destination / "dependencies.d"
            arguments = destination / "arguments.json"
            log = destination / "generator.log"
            self.record_log(log)
            flags = reflection_flags(node)
            context = nullcontext({})
            if module_map:
                # Use exactly the consumer's search order, flags, map and
                # validated cache generation. The script remains textual.
                # Keep the same tracked script roots as Build.compile. Only an
                # independently proven native writer may omit them. The flags
                # passed to the reflection parser retain the full search order.
                compiler_key = {**key, "arguments": node.get("arguments", []),
                                "script_quotes": list(map(str, quotes)),
                                "include_dirs": list(map(str, user_includes)),
                                "system_include_dirs": list(map(str, system_includes))}
                context = self.consumer_modules(module_map, compiler_key, flags)
            with context as module_inputs:
                arguments.write_text(json.dumps([
                    *flags, "-MD", "-MV", "-fmodule-file-deps", "-MT", DEP_TARGET[:-1],
                    "-MF", depfile.as_posix(),
                ]), encoding="utf-8")
                with log.open("w", encoding="utf-8") as output:
                    exit_code = subprocess.run([
                        sys.executable, "-B", str(GENERATOR.resolve()), "--managed-load",
                        *(["--typed-ast"] if self.batch_reflection else []),
                        "--worker", str(self.worker), "--arguments", str(arguments),
                        "--header", str(header), "--module", declaration["module"],
                        "--output", str(generated), "--metadata-output", str(metadata),
                    ], cwd=self.directory, env=self.environment, stdout=output, stderr=subprocess.STDOUT).returncode
                if exit_code:
                    raise ValueError(f"Typed reflection generator exited {exit_code}. See {log}")
            actual = generated / (header.stem + ".generated.h")
            if preview and preview.read_bytes() != actual.read_bytes():
                raise ValueError(f"The generated header does not match Clang's declarations for {header}")
            registration = generated / (header.stem + ".generated.cpp")
            if preview:
                # There is only one include root for the checked header.
                # A sibling copy next to the .cpp would be found first by
                # MSVC's ancestor-file search extension.
                target = destination / "registration" / registration.name
                target.parent.mkdir()
                registration.replace(target)
                registration = target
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
                "header": preview or actual,
                "source": registration,
                "metadata": metadata,
            }, dependencies.union(inputs, map(Path, module_inputs))

        return self.action(f'generate-{declaration["id"]}', key, generate_outputs, source=header)

def validate_profile(profile):
    declarations = profile["typed_headers"]
    links = profile["links"]
    objects = profile["objects"]
    if len(declarations) != 1 or len(links) != 1:
        raise ValueError("A managed profile requires one script package and one link target")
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


def read_generated_metadata(path, header, module, additional=()):
    metadata = json.loads(path.read_text(encoding="utf-8"))
    source = metadata["source"]
    defaults = metadata["defaults"]
    fields = metadata["fields"]
    classes = metadata["classes"]
    structs = metadata.get("structs", [])
    if (not isinstance(source["path"], str) or Path(source["path"]).resolve() != header
            or type(source["line"]) is not int or source["line"] < 1
            or not isinstance(defaults, dict)
            or any(type(value) is not int or not -2147483648 <= value <= 2147483647 for value in defaults.values())
            or not SHA256.fullmatch(metadata["compatibility_header_sha256"])
            or not isinstance(fields, list)
            or any(not isinstance(field["name"], str) or not field["name"]
                   or not SHA256.fullmatch(field["declaration_sha256"]) for field in fields)
            or (metadata["additive_base_header_sha256"] != ""
                and not SHA256.fullmatch(metadata["additive_base_header_sha256"]))
            or not SHA256.fullmatch(metadata["glue_abi_sha256"])):
        raise ValueError(f"Invalid typed reflection metadata in {path}")
    class_path = re.compile(rf"/Script/{re.escape(module)}\.[A-Za-z_][A-Za-z_0-9]*")
    allowed = {source["path"], *(str(p) for p in additional)}
    if not isinstance(classes, list) or not isinstance(structs, list):
        raise ValueError(f"Invalid typed class or struct list in {path}")
    types = classes + structs
    if (not types or types[0]["source"] != source
            or any(not class_path.fullmatch(entry["path"]) or entry["source"]["path"] not in allowed
                   or type(entry["source"]["line"]) is not int or entry["source"]["line"] < 1 for entry in types)
            or len({entry['path'].casefold() for entry in types}) != len(types)):
        raise ValueError(f"Invalid typed class list or struct list in {path}")
    return metadata


def _part_contexts(build):
    result = []
    for part in getattr(build, "registration_parts", ()):
        context = dict(part)
        module_map = context.pop("header_module_map", None)
        if module_map:
            context["map"] = (build.generated_map_declarations.get(str(module_map))
                              or build.file_hash(build.path(module_map)))
        result.append(context)
    return result


def registration_compatibility(build, profile, consumer, header, generated, metadata):
    """Identity of the classes shared with the active Editor, for plugin-owned plans only.

    The whole DLL is relinked. An extra implementation file is not by itself
    an ABI change. Declaration discovery and the compiled registration, on
    the other hand, must agree on the class and all its real header inputs.
    This key is never used for deciding whether to reuse an OBJ or a PCM.
    """
    declaration, = profile["typed_headers"]
    link, = profile["links"]
    token = declaration["id"]
    if declaration["objects"] != [consumer["id"]] or profile.get("pch_layers"):
        raise ValueError("Expected one standalone reflection owner in the generated profile")
    generation = build.actions[f"generate-{token}"]
    registration = build.actions[f"obj-{token}"]
    # A detached package does not include class headers. In that mode each
    # script header still has to be present in its own compiled part below.
    detached = "package_version" in generated
    if detached and not getattr(build, "registration_parts", None):
        raise ValueError("Missing registration parts for the package version")
    for action in ((generation,) if detached else (generation, registration)):
        for path in [header, *(build.path(p) for p in declaration.get("additional_headers", []))]:
            if str(path) not in action["inputs"]:
                raise ValueError(f"Missing class declaration dependency in the registration plan: {path}")

    # Keep the effective owner flags, ordered search roots and the actual
    # generated map contents. A different cache directory can hold the same
    # map after a sibling .cpp was added to a watched directory.
    owner = dict(consumer)
    module_map = owner.pop("header_module_map", None)
    context = {k: v for k, v in profile.items() if k not in ("source_roots", "objects", "links")}
    context["owner"] = owner
    context["link"] = {k: v for k, v in link.items() if k != "objects"}
    if module_map:
        # A lookup hint changes the map/PCM/OBJ cache keys, not the installed
        # class ABI. Use the ordered declarations of maps we generated ourselves.
        # Explicit maps and all actual header digests remain fully checked.
        context["map"] = (build.generated_map_declarations.get(str(module_map))
                          or build.file_hash(build.path(module_map)))
    inputs = build.snapshot([Path(__file__).with_name("BuildIncremental.py").resolve(),
                             *(build.path(lib) for lib in link.get("libraries", []))])
    outputs = set(generation["outputs"].values())
    output_maps = {module_map}
    dependencies = set(generation["inputs"]).union(registration["inputs"])
    if detached:
        data = build.actions["obj-" + token + "-version"]
        version = str(build.package_version_directory / "PackageVersion.cpp")
        if (version not in data["inputs"]
                or build.registration_sources.get(version) != build.file_hash(generated["package_version"])):
            raise ValueError("Missing generated package version dependency")
        dependencies.update(data["inputs"])
    parts = getattr(build, "registration_parts", ())
    if parts:
        context["parts"] = _part_contexts(build)
        outputs.update(build.registration_sources)
        headers = [header, *(build.path(p) for p in declaration.get("additional_headers", []))]
        for part, owner_header in zip(parts, headers, strict=True):
            inputs_for_part = build.actions["obj-"+part["id"]]["inputs"]
            if str(owner_header) not in inputs_for_part:
                raise ValueError(f"Missing UHT part dependency: {owner_header}")
            dependencies.update(inputs_for_part)
            output_maps.add(part.get("header_module_map"))
    pcm_root = module_root(build)
    modules = set()
    for path in dependencies:
        if path in outputs or path in output_maps:
            continue
        # header_modules verifies the actual PCMs and records the complete
        # native input closure alongside them. Keep those source digests and
        # module names instead of the generation-dependent PCM filenames.
        if module_map and path.endswith(".pcm") and Path(path).is_relative_to(pcm_root):
            modules.add(Path(path).stem.split("-", 1)[0])
            continue
        inputs[path] = build.hashes.get(path) or build.file_hash(Path(path))
    if reload := getattr(build, "script_reload", None):
        if getattr(reload, "native_uht", False):
            import ScriptLayout
            tracked = [header, *(build.path(p) for p in declaration.get("additional_headers", []))]
            reload.layout = ScriptLayout.evidence(build, reload, tracked, generated, metadata,
                                                  context, inputs, modules)
    inputs[str(header)] = metadata["compatibility_header_sha256"]
    # The Editor must invalidate its last-installed receipt when a tool that
    # actually participates in this registration identity is upgraded offline.
    # Keep unrelated CLI scripts and method bodies out of that decision.
    tool_dir = Path(__file__).resolve().parent
    build.registration_tools = sorted(p.name for p in map(Path, inputs)
                                      if p.suffix.lower() == ".py" and p.parent == tool_dir)
    return fingerprint({"version": 1, "registration": context, "inputs": inputs, "modules": sorted(modules),
                        "header": build.file_hash(generated["header"]), "glue": metadata["glue_abi_sha256"]})


def _mirror_type(root, header, payload, structs):
    """Recognize an unmodified, data-only mirror. Never infer ownership from a type name."""
    if len(structs) != 1 or not header.is_relative_to(root / "Game"):
        return None
    from DiscoveryProof import verified_struct_stamp
    content = payload.removeprefix(b"\xef\xbb\xbf")
    stamp = verified_struct_stamp(content)
    if not stamp:
        return None
    body = content[len(stamp)+1:]
    path = structs[0]
    # Only the struct exporter owns this spelling. A UCLASS, enum or custom
    # declaration must never slip into the set of independently added types.
    name = re.escape(path.split(".")[-1]).encode()
    if not re.fullmatch(
            rb'#pragma once\n#include "CoreMinimal.h"\n(?:#include "Game/[\w/]+\.h"\n)*'
            rb'#include "' + re.escape(header.stem.encode()) + rb'\.generated.h"\n\n'
            rb'USTRUCT\(BlueprintType\)\nstruct F' + name + rb'(?: : public F\w+)?\n\{\n    GENERATED_BODY\(\)\n\n'
            rb'(?:    UPROPERTY\([^\n]*\)\n    [\w<> ]+(?: = [^\n]+)?;\n)*\};\n', body):
        return None
    return path


def _inline_mirror(root, header, payload, structs, reload):
    """Accept a new owned mirror with ordinary inline methods, never a changed old type.

    The stamp proves the file still matches the editor export. Check its
    declarations against both the compiler records and the reflected field
    analysis. Unsupported syntax only removes the additive shortcut.
    """
    migration = getattr(reload, "migration", None)
    if (not migration or migration.get("version") != 1 or reload.conflicts
            or len(structs) != 1 or not header.is_relative_to(root / "Game")):
        return None
    path = structs[0]
    name = "F" + path.rsplit(".", 1)[-1]
    record = reload.records.get((str(header), name))
    shape = migration["types"].get(path)
    if (not record or not shape or not shape.get("struct") or not shape.get("layout")
            or record.get("vfptr", True) or record.get("vbptr", True)
            or any(record.get(k) != shape[k] for k in ("size", "alignment"))):
        return None
    from DiscoveryProof import verified_struct_stamp
    from TypedReflectionDiscovery import _tokens
    content = payload.removeprefix(b"\xef\xbb\xbf")
    stamp = verified_struct_stamp(content)
    if not stamp:
        return None
    declaration = re.fullmatch(
        rb'#pragma once\n#include "CoreMinimal.h"\n(?:#include "\w+(?:/\w+)*\.h"\n)*'
        rb'#include "' + re.escape(header.stem.encode()) + rb'\.generated.h"\n\n'
        rb'USTRUCT\(BlueprintType\)\nstruct ' + re.escape(name.encode()) +
        rb'(?: : public (F\w+))?\n\{\n    GENERATED_BODY\(\)\n\n(.*)\};\n',
        content[len(stamp)+1:], re.DOTALL)
    if not declaration:
        return None
    bases = ([dict(access=0, offset=0, type=declaration[1].decode())] if declaration[1] else [])
    if record.get("bases") != bases or re.search(rb'#|\\[ \t]*\n|\?\?|%:|\x00', declaration[2]):
        return None
    try:
        values = [t.text for t in _tokens(declaration[2].decode("utf-8"))]
        if set(values).intersection(("static", "thread_local", "virtual", "asm", "__asm", "__pragma")):
            return None
        i = 0
        for field, actual in zip(shape["fields"], record["fields"], strict=True):
            if values[i] != "UPROPERTY" or not field["reflected"] or actual["access"] != 0:
                return None
            i, spelling = PropertyReload._field(values, i)
            if (spelling["name"] != field["name"] or field["name"] != actual["name"]
                    or field["offset"] * 8 != actual["offset"] or field["size"] * 8 != actual["bits"]):
                return None
        # Do not consume a declaration, ctor, destructor, operator, static
        # storage or a second top-level declaration as an inline definition.
        methods = record["methods"]
        if len(methods) < 2 or methods[0]["name"] != "StaticStruct" or not methods[0]["static"]:
            return None
        for m in methods[1:]:
            if (m["access"] != 0 or m["static"] or m["virtual"] or m["pure"] or m["overrides"]
                    or not PropertyReload._identifier(values[i]) or values[i+1] != m["name"]
                    or not PropertyReload._identifier(m["name"]) or m["name"] == name):
                return None
            i = PropertyReload._end(values, i+2, "(", ")")
            if values[i] == "const":
                i += 1
            i = PropertyReload._end(values, i, "{", "}")
        return path if i == len(values) else None
    except (ValueError, IndexError, KeyError, TypeError):
        return None


def _append_inputs(actions, inputs, paths, inline_parts, mirrors):
    """Keep each private header digest with its consuming registration part.

    Shared dependencies stay in the package too. A new include in an old
    consumer (including an __has_include hit) cannot be hidden by adding a
    struct. Only a detached registration with the actual header is eligible.
    """
    if not inline_parts:
        return inputs
    shared = set()
    # Generated headers live in a directory named after the whole generation.
    # Their bytes are in each mirror key. Identify edges by owner and role so
    # adding an unrelated header cannot invalidate every existing dependency.
    owned = {p: (mirror, index) for mirror, headers in inline_parts.values() for index, p in enumerate(headers)}
    for name, action in actions.items():
        if name.startswith("obj-") and name not in inline_parts:
            shared.update(action["inputs"])
    exclusive = set()
    for name, (mirror, _) in inline_parts.items():
        used = set(actions[name]["inputs"])
        dependencies = paths.intersection(used)
        # Include shared inputs as well. If another TU later starts using
        # a previously private header, an old mirror still has its own proof.
        edges = sorted(owned[p] for p in owned.keys() & used)
        mirrors[mirror] = fingerprint([mirrors[mirror], {p: inputs[p] for p in dependencies}, edges])
        exclusive.update(p for p in dependencies - shared if p.endswith(".h"))
    fixed = {p: digest for p, digest in inputs.items() if p not in exclusive}
    for mirror, headers in inline_parts.values():
        if shared.intersection(headers):
            fixed[headers[0]] = mirrors[mirror]
    return fixed


def _class_append_profile(build, profile, declaration, layout_headers, parts, inputs, roots):
    """Prove each old TU independently. Adding a new actor may need extra PCMs,
    but never permit a change to an existing TU's inputs or flags."""
    if len(profile["links"]) != 1 or len(parts) != len(layout_headers):
        return None
    plan = {k: v for k, v in profile.items() if k not in ("source_roots", "typed_headers", "objects", "links")}
    plan["registration"] = {k: v for k, v in declaration.items() if k not in ("header", "additional_headers", "objects")}
    plan["link"] = {k: v for k, v in profile["links"][0].items() if k != "objects"}
    plan["tools"] = {path: inputs[path] for path in roots}
    # When one joined registrar becomes per-header TUs, a source may start
    # using the clone Worker. Compare the tools once for both generations.
    # Never ignore a forced header containing actual declarations or macros.
    shared = set()
    if getattr(build, "typed_clones", False):
        shared.add(str(build.clone_worker))
        text = build.clone_header.read_text(encoding="utf-8-sig")
        if re.sub(r"//[^\n]*", "", text).strip() == "#pragma once":
            shared.add(str(build.clone_header))
        plan["tools"].update(build.snapshot([Path(p) for p in shared]))
    units = {}
    generated = {str(build.generated_include / (h.stem + ".generated.h")): h
                 for h, *_ in layout_headers}
    known = {str(h) for h, *_ in layout_headers}

    def dependencies(name):
        action = build.actions.get("obj-" + name)
        if action is None:
            return None
        edges = {}
        for dep in action["inputs"]:
            if dep in shared:
                continue
            if dep in generated:
                edges["generated:" + str(generated[dep])] = True
            elif dep in known:
                edges["header:" + dep] = True
            elif dep in inputs:
                edges[dep] = inputs[dep]
            elif dep.endswith(".pcm") and Path(dep).is_relative_to(module_root(build)):
                edges["pcm:" + Path(dep).stem.split("-", 1)[0]] = True
        return fingerprint(edges)

    for path_info, part in zip(layout_headers, parts, strict=True):
        path, _, digest, generated_hash, owners, types, _ = path_info
        key = part["id"] if len(parts) > 1 else declaration["id"]
        edges = dependencies(key)
        if edges is None:
            return None
        options = {k: v for k, v in part.items() if k not in ("id", "source")}
        options["include_dirs"] = [p for p in options.get("include_dirs", ()) if p != str(build.generated_include)]
        units[str(path)] = fingerprint([digest, generated_hash, owners, types, options, edges])
    for node in profile["objects"]:
        path = build.path(node["source"])
        edges = dependencies(node["id"])
        if edges is None or str(path) in units:
            return None
        units[str(path)] = fingerprint([node, build.file_hash(path), edges])
    return dict(base=fingerprint(plan), units=units)


def property_layout(build, profile, header, metadata, owner, *, schema_result=None, native_defaults=False,
                    append_result=None, class_result=None):
    """Separate key used only when the ordinary body compatibility check fails.

    The class is reconstructed by UE. Preserve the effective compilation
    environment, every external input and the rest of the authored header.
    Only the class's own UPROPERTY declarations and generator-owned outputs
    may vary. Never use this key for caching an object or skipping a compile.
    """
    if len(profile["typed_headers"]) != 1 or profile.get("pch_layers"):
        return None
    declaration = profile["typed_headers"][0]
    headers = [header, *(build.path(x) for x in declaration.get("additional_headers", ()))]
    generated = build.actions["generate-" + declaration["id"]]["outputs"]
    excluded = set(generated.values())
    excluded.update(getattr(build, "registration_sources", {}))
    shells, targets, fields = {}, [], []
    method_shells, methods = {}, {}
    schema_shells, schemas = {}, []
    default_shells = {}
    fixed, mirrors, layout_headers = {}, {}, []
    for source_header in headers:
        payload = source_header.read_bytes()
        digest = hashlib.sha256(payload).hexdigest()
        if digest != build.file_hash(source_header):
            raise ValueError(f"Script header changed while checking property edits: {source_header}")
        owners = [item["path"] for item in metadata["classes"]
                  if Path(item.get("source", {}).get("path", header)) == source_header]
        if append_result is not None:
            types = [item["path"] for item in metadata.get("structs", ())
                     if Path(item["source"]["path"]) == source_header]
            mirror = None if owners else _mirror_type(build.script_root, source_header, payload, types)
            generated_header = build.generated_include / (source_header.stem + ".generated.h")
            candidate = payload if native_defaults and not owners and not mirror else None
            layout_headers.append((source_header, mirror, digest, build.file_hash(generated_header), owners, types, candidate))
        text = payload.decode("utf-8-sig")
        record = None
        reload = getattr(build, "script_reload", None)
        if (native_defaults and reload and not reload.conflicts and len(owners) == 1 and
                source_header.parent == build.script_root / "ScriptBlueprints"):
            short = owners[0].rsplit(".", 1)[1]
            matches = [reload.records[(str(source_header), p + short)] for p in "UA"
                       if (str(source_header), p + short) in reload.records]
            if len(matches) == 1:
                record = matches[0]
        shape = PropertyReload.describe(text, owners[0], defaults=native_defaults, method_record=record) if len(owners) == 1 else None
        if shape and "method_shell" in shape:
            method_shells[str(source_header)] = shape["method_shell"]
            methods[owners[0]] = shape["methods"]
        if native_defaults:
            default_shells[str(source_header)] = ((shape["default_shell"], payload.startswith(b"\xef\xbb\xbf"))
                                                   if shape and "default_shell" in shape else digest)
        if schema_result is not None and metadata["classes"]:
            schema = PropertyReload.describe_schema(text, metadata["classes"][0]["path"].split(".")[0])
            if schema:
                schemas.append(schema)
            schema_shells[str(source_header)] = schema["shell"] if schema else digest
        # A sibling with custom storage, a constructor, multiple declarations
        # or only USTRUCTs is immutable. Do not weaken its content comparison.
        shells[str(source_header)] = shape["shell"] if shape else digest
        if shape:
            targets.append(owners[0])
            fields.extend(dict(field, owner=owners[0]) for field in shape["fields"])
        excluded.add(str(source_header))
        if build.generated_include:
            excluded.add(str(build.generated_include / (source_header.stem + ".generated.h")))
    if not targets and len(schemas) != 1 and append_result is None:
        return None
    paths, modules = set(), set()
    source = {n["id"]: str(build.path(n["source"])) for n in profile["objects"]}
    for name, action in build.actions.items():
        if not name.startswith("obj-"):
            continue
        own = source.get(name[4:])
        for path in action["inputs"]:
            if path in excluded or path == own or path in paths:
                continue
            if path.endswith(".pcm"):
                p = Path(path)
                if p.suffix == ".pcm" and p.is_relative_to(module_root(build)):
                    modules.add(p.stem.split("-", 1)[0])
                    continue
            if path not in build.generated_map_declarations:
                paths.add(path)
    # The generated module map and the mutable cache path can acquire
    # different names. The declarations and native input digests must agree.
    context = dict(owner)
    if getattr(build, "registration_parts", None):
        context["parts"] = _part_contexts(build)
    module_map = context.pop("header_module_map", None)
    if module_map:
        context["map"] = (build.generated_map_declarations.get(str(module_map))
                          or build.file_hash(build.path(module_map)))
    libraries = [build.path(x) for x in profile["links"][0].get("libraries", ())]
    sources = [Path(__file__), GENERATOR, DISCOVERY, Path(PropertyReload.__file__),
               GENERATOR.with_name("NativeUht.py"), GENERATOR.with_name("NativeUhtBridge.inl"),
               GENERATOR.with_name("BuildIncremental.py")]
    inputs = build.snapshot([p.resolve() for p in [*sources, *libraries]])
    tool_paths = list(inputs)
    append_paths = paths.difference(inputs) if append_result is not None else set()
    if append_paths:
        append_paths.difference_update(map(str, getattr(build, "global_inputs", ())))
    for path in paths:
        inputs[path] = build.hashes.get(path) or build.file_hash(Path(path))
    common = {"version": 3, "profile": profile, "owner": context, "inputs": inputs,
              "modules": sorted(modules), "classes": [item["path"] for item in metadata["classes"]]}
    reload = getattr(build, "script_reload", None)
    if reload and native_defaults and (metadata["classes"] or metadata.get("structs")):
        import NativeMigration
        reload.migration = NativeMigration.describe(build, reload, common, headers, metadata)
    if append_result is not None:
        # Only the owned set of declaration files, watch folders and generated
        # output path may grow. Keep all implementation bytes, effective flags,
        # real native inputs, existing UHT headers and module declarations.
        plan = {k: v for k, v in profile.items() if k not in ("source_roots", "typed_headers")}
        plan["declaration"] = {k: v for k, v in declaration.items() if k not in ("header", "additional_headers")}
        # With a single header the owner compiles its registration directly.
        # Once split, compare the part which still compiles that header. The
        # detached package only imports CoreUObject, not the Actor's modules.
        parts = context.get("parts") or [context] * len(layout_headers)
        inline_parts = {}
        for (path, mirror, digest, generated_hash, owners, types, payload), part in zip(layout_headers, parts, strict=True):
            options = {k: v for k, v in part.items() if k not in ("id", "source")}
            options["include_dirs"] = [p for p in options.get("include_dirs", ()) if p != str(build.generated_include)]
            key = fingerprint([str(path), digest, generated_hash, owners, types, options])
            if payload is not None and context.get("parts"):
                mirror = _inline_mirror(build.script_root, path, payload, types, reload)
                if mirror:
                    action = "obj-" + part["id"]
                    if str(path) not in build.actions[action]["inputs"]:
                        raise ValueError(f"Missing inline mirror dependency: {path}")
                    inline_parts[action] = (mirror, (str(path), str(build.generated_include / (path.stem + ".generated.h"))))
                    key = fingerprint([key, reload.migration["types"][mirror]["layout"]])
            if mirror:
                mirrors[mirror] = key
            else:
                fixed[str(path)] = key
        bodies = {p: build.file_hash(Path(p)) for p in source.values()}
        # Adding a type can change which mirror sorts first in a struct-only
        # package. Its synthetic TU is just an absolute include. Exclude only
        # that exact generated line, never a user TU with the same basename.
        if not metadata["classes"] and "module" in declaration:
            from CreateTypedProfile import header_unit
            anchor, expected = header_unit(build.directory, declaration["module"], header)
            if bodies.get(str(anchor)) == hashlib.sha256(expected).hexdigest():
                del bodies[str(anchor)]
        immutable = _append_inputs(build.actions, inputs, append_paths, inline_parts, mirrors)
        base = fingerprint(dict(common, profile=plan, owner=None, bodies=bodies, fixed=fixed, inputs=immutable))
        append_result.update(base=base, mirrors=mirrors)
        if class_result is not None and (len(layout_headers) == 1 or context.get("parts")):
            proof = _class_append_profile(build, profile, declaration, layout_headers, parts, inputs, tool_paths)
            if proof:
                class_result.update(proof)
    if len(schemas) == 1:
        path = schemas[0]["path"]
        schema_result.update(base=fingerprint(dict(common, schema_shells=schema_shells, schema=path)),
                             targets=[path], fields=[dict(f, owner=path) for f in schemas[0]["fields"]])
    if not targets:
        return None
    result = {"base": fingerprint(dict(common, shells=shells, targets=targets)), "targets": targets, "fields": fields}
    if methods:
        result["method_base"] = fingerprint(dict(common, shells={**shells, **method_shells}, targets=targets))
        result["methods"] = methods
    if native_defaults and any("literal" in f for f in fields):
        # Reinstance can also change method bodies. In-place default edits
        # require the whole authored implementation to be byte-identical.
        bodies = {path: build.hashes.get(path) or build.file_hash(Path(path)) for path in source.values()}
        result["default_base"] = fingerprint({"headers": default_shells, "bodies": bodies})
    return result


def build_compatibility(build, profile, authored, header, generated, metadata, *, managed_owner=None):
    body = None
    if managed_owner is not None:
        body = registration_compatibility(build, profile, managed_owner, header, generated, metadata)
        if len(authored) != 1 or not metadata["additive_base_header_sha256"]:
            return body, None
    # Preserve the full original identity for hand-authored plans and the
    # stricter, single-implementation structural migration protocol.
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
    input_names = set()
    for name, action in build.actions.items():
        # An authored source included by another action remains a compatibility input.
        own = str(authored_sources.get(name, "")).casefold()
        input_names.update(value for value in action["inputs"] if value.casefold() != own)
    # Every action input was already verified or snapshotted by this job.
    # Keep exact paths in the fingerprint without parsing and sorting the
    # entire UE include tree again for each body edit.
    input_hashes = build.snapshot(inputs - outputs)
    output_names = {str(path).casefold() for path in outputs}
    for path in input_names:
        if path.casefold() not in output_names:
            input_hashes[path] = build.hashes.get(path) or build.file_hash(Path(path))
    input_hashes[str(header)] = metadata["compatibility_header_sha256"]
    compatibility = body or fingerprint({
        "profile": profile,
        "inputs": input_hashes,
        "generated": {
            "header": build.file_hash(generated["header"]),
            "source": metadata["glue_abi_sha256"],
        },
    })
    # Only this DLL compiles against the script's native layout in the first
    # managed structural profile. Multiple authored TUs need a wider closure.
    if len(authored) != 1 or not metadata["additive_base_header_sha256"]:
        return compatibility, None
    input_hashes[str(header)] = metadata["additive_base_header_sha256"]
    structural = {"base": fingerprint({"profile": profile, "inputs": input_hashes}),
                  "fields": metadata["fields"]}
    return compatibility, structural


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
        elif (flag != "-gmodules" and flag not in DEPENDENCY_FLAGS and not flag.startswith(DEPENDENCY_PATH_FLAGS)
              and not flag.startswith(("-dependency-file=", "-serialize-diagnostics="))):
            flags.append(flag)
    return flags, opaque_pch


def compile_database(build, authored, pch_layers, *, header=None, owner=None, additional=()):
    layers = {layer["id"]: layer for layer in pch_layers}
    commands = []
    omitted_pch = []
    header_owners = {build.path(n["source"]).with_suffix(".h"): n["id"] for n in authored}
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
        commands.append({"directory": build.directory.as_posix(), "file": source,
                         "arguments": [*arguments, "-x", "c++", "-c", source]})
        for p in ([header, *additional] if header is not None else []):
            if node["id"] != (owner if p == header else header_owners.get(p, owner)):
                continue
            # A header is often the first visible tab. Resolve its generated
            # include, macros and native types with the same consumer flags.
            path = build.path(p).as_posix()
            commands.append({"directory": build.directory.as_posix(), "file": path,
                             "arguments": [*arguments, "-x", "c++", "-fsyntax-only", path]})
        if has_opaque_pch:
            omitted_pch.append(source)
    return commands, omitted_pch


def prepare_clones(build, profile, nodes):
    """Select resolved, standalone translation units without forced includes."""
    worker = profile.get("win64_typed_clone")
    if not worker:
        return
    if not isinstance(worker, str) or not profile.get("win64_ue_modules", {}).get("header_modules"):
        raise ValueError("win64_typed_clone requires automatic header modules and a Worker path")
    build.clone_worker = build.path(worker)
    if not build.clone_worker.is_file():
        build.report("File clone Worker unavailable. Using the regular file compiler.")
        return
    build.clone_header = GENERATOR.with_name("Preambles") / "File.h"
    build.typed_clones = True
    build.binary_paths.add(build.clone_worker)
    build.clone_objects = {node["id"] for node in nodes if node.get("header_module_map")
                           and not any(a.startswith(("-include", "/FI")) for a in node.get("arguments", []))}


def script_includes(build, node, header, *, managed_profile):
    # Quoted includes already search the file's own directory, even when
    # the clone includes the TU by absolute path. Exposing that directory
    # via -I would also put every new sibling into the native PCM key.
    # Keep explicit search paths and the legacy cross-directory lookup.
    roots = [str(build.generated_include)]
    source = build.path(node["source"])
    if managed_profile and source.name == "UEClingHeaderUnit.cpp":
        # Only the generated absolute include can skip the cross-directory
        # search path. User code with the same basename keeps its normal -I.
        from CreateTypedProfile import header_unit
        anchor, expected = header_unit(build.directory, source.parent.name, header)
        if source == anchor and source.read_bytes() == expected:
            source = header
    if not managed_profile or source.parent != header.parent:
        roots.append(str(header.parent))
    return list(dict.fromkeys([*roots, *node.get("include_dirs", [])]))


def build_candidate(build, profile, profile_path, result, compile_commands=None, file_parent=None,
                    *, managed_profile=False):
    # Keep transient paths and discovered options out of the profile fingerprint.
    original_profile = profile
    profile = deepcopy(profile)
    declaration, link, authored = validate_profile(profile)
    if build.clone_objects:
        raise ValueError("Use win64_typed_clone with automatic typed profiles")
    modules = profile.get("win64_ue_modules")
    if "win64_ue_modules" in profile and (not isinstance(modules, dict) or profile.get("pch_layers")
                                          or not all(isinstance(modules.get(k), str) for k in ("ubt", "uht"))):
        raise ValueError("Automatic typed UE modules require a file profile without PCH")
    build.check_target(profile, modules)
    configure_ue_layout(build, profile)
    configure_dynamic_crt(profile)
    reload = getattr(build, "script_reload", None)
    if reload:
        reload.configure(authored)
    implementation = next(node for node in authored if node["id"] == declaration["objects"][0])
    header = build.path(declaration["header"])
    extra = declaration.get("additional_headers", [])
    if not isinstance(extra, list) or not all(isinstance(p, str) and p for p in extra):
        raise ValueError("additional_headers must be a list of authored header paths")
    additional = [build.path(p) for p in extra]
    if additional and (not modules or declaration.get("reflection", "auto") not in ("uht", "auto")):
        raise ValueError("Multiple reflected headers require native UHT and the Editor target exports")
    tracked = [profile_path, header, *additional, *(build.path(node["source"]) for node in authored),
               *(build.path(path) for path in profile.get("target_inputs", {}))]
    source_snapshot = build.snapshot(tracked)
    authored_ids = set(declaration["objects"])
    with (locked_cache(build.cache), getattr(build, "early_clones", nullcontext()),
          getattr(build, "uht_startup", nullcontext())):
        initialize_caches(build, profile)
        persist_search = (managed_profile and modules and build.native_search
                          and os.environ.get("UECLING_PERSISTENT_SEARCH") != "off")
        if persist_search:
            import SearchSnapshot
            SearchSnapshot.resume(build, modules)
        if modules:
            build.configure_header_cache(profile, before_discovery=True)
        build.stage = "pch"
        pch_layers = profile.get("pch_layers", [])
        layers = build.pch_layers(pch_layers)
        parent = layers[implementation["pch"]] if implementation.get("pch") else None
        build.stage = "generate"
        preview = None
        native_uht = False
        if modules:
            import NativeUht
            # File-backed Script Blueprints need UHT from the first class, including
            # an empty UObject. Do not change registration ABI on the second save.
            blueprint = managed_profile and header.parent == build.script_root / "ScriptBlueprints"
            native_uht = blueprint or bool(additional) or NativeUht.use_uht(header, declaration.get("reflection", "auto"))
        if native_uht or (managed_profile and modules):
            # Both generators build the same script package inside this DLL.
            # Moving a field to UHT (e.g. FString) must keep the owner flags.
            api = declaration["module"].upper()
            for node in authored:
                node.setdefault("arguments", []).extend(["-D"+api+"_API=", "-D"+api+"_NON_ATTRIBUTED_API="])
        split = bool(managed_profile and native_uht and additional and modules.get("header_modules")
                     and os.getenv("UECLING_SPLIT_REGISTRATION", "on").lower() not in ("0", "off"))
        if native_uht:
            result["reflection"] = "uht"
            generated = NativeUht.generate(build, declaration, header, modules, additional, split=split)
            # Keep the real UHT output as an immutable action artifact. A new
            # UUID in the Clang include roots would discard every native PCM
            # on a script declaration edit even when no UE input changed.
            build.publish_headers(declaration, [
                (p, generated["header" if not i else f"header{i}"].read_text(encoding="utf-8"))
                for i, p in enumerate([header, *additional])])
        elif build.batch_reflection and modules and modules.get("header_modules"):
            preview = build.preview(declaration, header)
        if not preview and not native_uht:
            generated = build.generate(declaration, implementation, parent, modules)
            build.generated_include = generated["header"].parent
        if managed_profile and build.generated_include.parent == build.cache / "typed-current":
            build.script_header_root = build.path(build.generated_include)
            # Never treat a directory explicitly supplied by the profile as
            # the implicit owner path, even when it happens to be identical.
            if not any(build.path(p) == header.parent for node in authored for p in node.get("include_dirs", [])):
                build.script_owner_root = header.parent
        authored_nodes = [
            {**node, "include_dirs": script_includes(build, node, header, managed_profile=managed_profile)}
            if managed_profile or node["id"] in authored_ids else node
            for node in authored
        ]
        build.stage = "modules"
        # Registration is generated from the header consumed by the first TU.
        # Reuse its resolved search order, macros and module cache verbatim.
        link_inputs = [name for name in link["objects"] if name != declaration["id"]]
        discovery = list(authored_nodes)
        version_node = None
        # Both the single-header generator and UHT can include a declaration
        # by absolute path. Check its siblings for quoted lookups without
        # adding the script directory to Clang's include search order.
        build.registration_header_roots = tuple(dict.fromkeys(p.parent for p in (header, *additional)))
        if additional:
            # The first TU need not include all secondary headers. Discover
            # native imports for the joined registration independently.
            group = (build.publish_registration(generated, [header, *additional]) if split else [generated["source"]])
            source_snapshot.update(build.registration_sources)
            build.registration_directory = group[0].parent
            registration = {**next(n for n in authored_nodes if n["id"] == implementation["id"]),
                            "id": declaration["id"], "source": str(group[0])}
            registration = deepcopy(registration)
            discovery.append(registration)
            link_inputs.append(registration["id"])
            if split:
                for i, source in enumerate(group[1:]):
                    part = dict(deepcopy(registration), id=f"{declaration['id']}-{i}", source=str(source))
                    build.registration_parts.append(part)
                    discovery.append(part)
                    link_inputs.append(part["id"])
                validate_names(discovery, "object")
                link = dict(link, objects=[*link["objects"], *(n["id"] for n in build.registration_parts)])
                if "package_version" in generated:
                    # Two literal uint32s generated from UHT. No headers,
                    # script macros or import libraries are needed for data.
                    version = build.package_version_directory / "PackageVersion.cpp"
                    version_node = dict(id=declaration["id"] + "-version", source=str(version),
                                        arguments=["-std=c++20", "-fms-runtime-lib=dll"])
                    build.package_version_node = version_node
                    validate_names([*discovery, version_node], "object")
                    link["objects"].append(version_node["id"])
                    build.report("UHT class bindings in parts, package version in data object")
                build.report(f"UHT registration parts={len(build.registration_parts)}")
        resolved_link = {**link, "objects": link_inputs, "libraries": list(link.get("libraries", []))}
        plan = {**profile, "objects": discovery, "links": [resolved_link]}
        resolved, module_index = prepare_file_inputs(
            build, plan, reflection_owner=implementation["id"] if managed_profile else None)
        if resolved is not None:
            result["ue_modules"] = resolved
            if getattr(build, "early_clones", None) is not None:
                build.early_clones.modules = resolved
        consumer = next(node for node in authored_nodes if node["id"] == implementation["id"])
        if preview:
            build.stage = "generate"
            generated = build.generate(declaration, consumer, parent, modules, preview)
        metadata = read_generated_metadata(generated["metadata"], header, declaration["module"], additional)
        if not additional:
            build.registration_directory = generated["source"].parent
        if additional:
            # Use the actual registration search order and flags as ABI
            # inputs. Its per-action output path is not part of the ABI.
            consumer = {**registration, "id": consumer["id"], "source": consumer["source"]}
        else:
            registration = {**consumer, "id": declaration["id"], "source": str(generated["source"])}

        build.stage = "compile"
        # Only the managed multi-header UHT registration has its own verified
        # module discovery and a dedicated read-only slot in the Editor pool.
        joined = (managed_profile and native_uht and additional and not layers
                  and registration["id"] == "registration" and getattr(build, "clone_registration", False))
        files = [*authored_nodes, *build.registration_parts]
        if version_node is not None:
            files.append(version_node)
        prepare_clones(build, profile, [*files, registration] if joined else files)
        lifetime = nullcontext(file_parent)
        if build.clone_objects and file_parent is None:
            from FileClone import FileClone
            lifetime = FileClone()
        with lifetime as build.file_parent:
            objects = build.objects([*files, registration], layers)
        build.stage = "link"
        if module_index is not None:
            from Win64UeImports import resolve_imports
            # A single-header registration inherits the implementation's
            # compile environment but has its own OBJ and header dependencies.
            sources = resolved
            if not additional:
                sources = {**resolved, declaration["id"]: resolved[implementation["id"]]}
            resolve_imports(build, module_index, sources, {**resolved_link, "objects": link["objects"]}, objects)
        result["notebook"] = notebook_context(build, authored_nodes, resolved_link)
        # A struct-only TU may not import Engine. Publish the accepted UHT
        # header directory independently of whether a reusable Editor PCM
        # context could be produced. Never discover this directory by mtime.
        if managed_profile and native_uht:
            result["script_generated_include"] = str(build.generated_include)
        image = {**link, "libraries": resolved_link["libraries"]}
        if reload:
            reload.native_uht = native_uht
            reload.inspect([*files, registration], objects)
        outputs = build.link(image, objects)
        links = {link["id"]: {kind: str(path) for kind, path in outputs.items()}}
        build.stage = "verify"
        if build.inputs_changed(source_snapshot):
            raise ValueError("An authored source or project profile changed during the build")
        compatibility, structural = build_compatibility(
            build, original_profile, authored, header, generated, metadata,
            managed_owner=consumer if managed_profile else None)
        if managed_profile:
            schema = {}
            additions = {} if native_uht else None
            class_addition = {}
            result["property_reload"] = property_layout(build, original_profile, header, metadata, consumer,
                                                        schema_result=schema, native_defaults=native_uht,
                                                        append_result=additions, class_result=class_addition)
            if class_addition:
                result["class_append"] = class_addition
            if additions:
                result["struct_append"] = additions
            if schema:
                result["schema_reload"] = schema
        if reload:
            reload.finish(image, objects, result)
            if getattr(reload, "layout", None):
                result["native_layout"] = reload.layout
            if getattr(reload, "migration", None):
                result["native_migration"] = reload.migration
        result["compatibility_scope"] = "registration" if managed_profile else "full-profile"
        if managed_profile:
            result["registration_tools"] = build.registration_tools
        generation = fingerprint({"links": links, "dll": build.file_hash(outputs["dll"])})
        save_caches(build)
        build.save_graph()
        if compile_commands is not None:
            try:
                commands, omitted_pch = compile_database(build, authored_nodes, pch_layers,
                                                          header=header, owner=consumer["id"], additional=additional)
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
        if persist_search:
            SearchSnapshot.save(build, modules)
    result.update({
        "ok": True, "stage": "complete", "generation": generation, "compatibility": compatibility,
        "links": links, "graph": str(build.graph_path),
        "source": metadata["source"], "defaults": metadata["defaults"], "classes": metadata["classes"],
        "structs": metadata.get("structs", []),
        "structural": structural,
    })


def diagnostic_lines(log, contents):
    if log.name != "clone.log":
        # A normal clang log can also contain code excerpts and carets.
        yield from contents
        return
    # FileDiagnostics emits only formatted diagnostics. An expression (e.g.
    # a constexpr lambda) can span several lines before the user's actual
    # static_assert message. Keep the original log and give Slate one line.
    parts = []
    for raw in contents:
        line = raw.strip()
        if not line:
            continue
        if line.startswith(("error: ", "fatal error: ", "warning: ", "note: ")):
            line = "clang: " + line
        if parts and (CLANG_DIAGNOSTIC.match(line) or TOOL_DIAGNOSTIC.match(line)):
            yield " ".join(parts)
            parts = []
        parts.append(line)
    if parts:
        yield " ".join(parts)


def collect_diagnostics(build, result):
    for stage, log in build.logs:
        if not log.is_file():
            continue
        pending_link = None
        with log.open(encoding="utf-8", errors="replace") as contents:
            for line in diagnostic_lines(log, contents):
                line = line.strip()
                # LLD prints the source on a separate line, then a COFF
                # object and function. Use the first real source location.
                if pending_link is not None and line.startswith(">>>"):
                    if match := LLD_REFERENCE.match(line):
                        path, row, column = match.groups()
                        if int(row) > 0:
                            pending_link.update(path=path, line=int(row), column=int(column or 0))
                            pending_link = None
                    continue
                if line:
                    pending_link = None
                diagnostic = {"stage": stage, "log": str(log)}
                if match := CLANG_DIAGNOSTIC.match(line):
                    path, row, column, severity, message = match.groups()
                    diagnostic.update(path=path, line=int(row), column=int(column or 0))
                elif match := UHT_DIAGNOSTIC.match(line):
                    path, row, column, severity, message = match.groups()
                    diagnostic.update(path=path.strip(), line=int(row), column=int(column or 0))
                    severity = severity.lower()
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
                diagnostic.update(severity=severity, message=message)
                result["diagnostics"].append(diagnostic)
                if stage == "link" and line.startswith("lld-link:"):
                    pending_link = diagnostic


def replace_json(path, text):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as file:
        file.write(text.encode("utf-8"))
        temporary = Path(file.name)
    try:
        replace_file(temporary, path)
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
        if sys.version_info < (3, 11):
            raise ValueError("BuildTypedScripts requires Python 3.11 or newer")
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
