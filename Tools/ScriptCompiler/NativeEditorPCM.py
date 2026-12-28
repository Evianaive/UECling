"""Prepare a read-only Win64 Editor PCM environment without a script package."""
import argparse
from pathlib import Path
import sys

from BuildIncremental import (
    Build, configure_dynamic_crt, configure_ue_layout, digest, initialize_caches,
    locked_cache, prepare_resolved_inputs, readonly_environment, save_caches, write_json,
)
from CreateTypedProfile import editor_inputs
from ResolveUeModules import check_ufunction_layout, export_digest


# Fixed, private translation unit. Never compile a source found in the project.
HEADERS = (
    ("Core", "CoreMinimal.h"),
    ("CoreUObject", "UObject/Object.h"),
    ("Engine", "Engine/World.h"),
    ("Engine", "GameFramework/Actor.h"),
    ("SlateCore", "Widgets/SWidget.h"),
    ("UMG", "Blueprint/UserWidget.h"),
)


class EditorSurfaceBuild(Build):
    def consumer_modules(self, module_map, key, arguments):
        names = self.native_module_sets[module_map]
        return self.header_modules(module_map, dict(key, native_modules=names), arguments)


def editor_headers(index, node, source):
    """Resolve the fixed includes in compiler order. A shadow must not become a native PCM."""
    roots = [source.parent, *(Path(p) for key in ("include_dirs", "system_include_dirs") for p in node[key])]
    matches = []
    for owner, spelling in HEADERS:
        path = next((root / spelling for root in roots if (root / spelling).is_file()), None)
        if path:
            path = path.resolve(strict=True)
            entry = index.native_header(path)
            if (entry and entry["module"] == owner and entry["include"] == spelling
                    and path.is_relative_to(Path(index.modules[owner]["Directory"]).resolve(strict=True))):
                matches.append(entry)
                continue
        raise ValueError(f"Missing or shadowed Editor header: {spelling}")
    return matches


def verify_target(plan):
    exports = {plan["win64_ue_modules"][k] for k in ("ubt", "uht")}
    for file, expected in plan["target_inputs"].items():
        path = Path(file)
        current = export_digest(path.read_bytes()) if file in exports else digest(path)
        if expected != current:
            raise ValueError(f"Editor target changed while preparing PCM: {path}")


def validate_environment(env, modules):
    if not env or not env.get("identity") or not env.get("pcm") or not modules:
        raise ValueError("No complete native Editor PCM environment")
    args = env["arguments"]
    if (not {"-fno-implicit-modules", "-fno-implicit-module-maps"}.issubset(args)
            or any(a.startswith(("-fimplicit-", "-fmodules-cache-path", "-include-pch")) for a in args)):
        raise ValueError("Expected a read-only native Editor environment")
    pins = set()
    for path in map(Path, env["pcm"]):
        if path.suffix != ".pcm" or not path.is_absolute() or not path.is_file():
            raise ValueError(f"Missing native PCM: {path}")
        pins.add(f"-fmodule-file={path.stem.split('-')[0]}={path}")
    if {a for a in args if a.startswith("-fmodule-file=")} != pins:
        raise ValueError("Native PCM bindings differ from the verified generation")
    libs = {p.name.casefold() for p in map(Path, env["libraries"]) if p.is_absolute() and p.is_file()}
    for name in modules:
        if f"UnrealEditor-{name}.lib".casefold() not in libs:
            raise ValueError(f"Missing Editor import library for {name}")


def prepare(project, engine, worker, root, modules, fast, report):
    project = project.resolve(strict=True)
    root = root.resolve()
    plan, node, index, _ = editor_inputs(project, worker, engine_dir=engine)
    if fast:
        node["arguments"].append("-gmodules")
    index.expand(node, modules)
    source = root / "input" / "EditorSurface.cpp"
    node.update(id="EditorSurface", source=str(source))
    plan.update(directory=str(project.parent), cache=str(root / "cache"), objects=[node], links=[])
    configure_dynamic_crt(plan)
    build = EditorSurfaceBuild(root / "EditorSurface.json", plan, None, report)
    build.track_resolved_native_headers = True
    configure_ue_layout(build, plan)
    with locked_cache(build.cache):
        data = "".join(f'#include "{name}"\n' for _, name in HEADERS).encode()
        source.parent.mkdir(parents=True, exist_ok=True)
        if not source.is_file() or source.read_bytes() != data:
            source.write_bytes(data)
        initialize_caches(build, plan)
        build.pcm_target = "Win64_Editor"
        build.configure_header_cache(plan, before_discovery=True)
        check_ufunction_layout(index, [node])
        index.add_engine_source(node)
        matches = editor_headers(index, node, source)
        owners = list(dict.fromkeys(item["module"] for item in matches))
        index.expand(node, owners)
        resolved = {node["id"]: dict(matches=matches, modules=owners,
                                      libraries=[index.library(m) for m in owners])}
        prepare_resolved_inputs(build, plan, resolved, index)
        # Match the independent native key used by TypedBuild only for the
        # same complete map. Never treat a script-dependent TU as native.
        names = tuple("UE" + n for n in resolved[node["id"]]["pcm_candidates"])
        if not names:
            raise ValueError("No Editor PCM candidates")
        build.native_module_sets[build.path(node["header_module_map"])] = names
        build.objects([node], {})
        libs = list(dict.fromkeys([index.library(m) for m in modules] + resolved[node["id"]]["libraries"]))
        env = readonly_environment(build, [node], dict(libraries=libs))
        validate_environment(env, modules)
        if sorted(Path(p).stem.split("-")[0] for p in env["pcm"]) != sorted(names):
            raise ValueError("Incomplete native Editor module set")
        if source.read_bytes() != data:
            raise ValueError("Editor surface changed during preparation")
        verify_target(plan)
        save_caches(build)
        # The consumer uses this list for a cheap in-session invalidation check.
        env["watch"] = list(dict.fromkeys([*plan["target_inputs"], *map(str, build.global_inputs),
                                           *(a.split("=", 1)[1] for a in env["arguments"]
                                             if a.startswith("-fmodule-map-file="))]))
        return env


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("project", "engine", "worker", "root", "result"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--module", action="append", dest="modules", required=True)
    parser.add_argument("--fast", action="store_true")
    args = parser.parse_args()
    try:
        env = prepare(args.project, args.engine, args.worker, args.root, args.modules,
                      args.fast, lambda message: print(message, file=sys.stderr))
        write_json(args.result, env)
    except (OSError, KeyError, ValueError, RuntimeError) as exc:
        print(f"Native Editor PCM preparation failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
