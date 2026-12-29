"""Read-only generation and input checks shared by the native Editor service and its tests."""

from pathlib import Path
from contextlib import contextmanager

from PcmProgress import observe_modules

from BuildIncremental import Build, digest
from ResolveUeModules import export_digest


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
    def prepare_action(self, name, key, *args, **kwargs):
        result = super().prepare_action(name, key, *args, **kwargs)
        if hasattr(self, "surface_indexes"):
            self.surface_indexes.add(self.cache / name / "current.json")
            if key.get("untracked_search") or result[0] is None:
                # Validate a freshly generated action through the usual hot
                # reader at least once before sharing it with later jobs.
                self.surface_proven = False
        return result

    @contextmanager
    def consumer_modules(self, module_map, key, arguments):
        names = self.native_module_sets[module_map]
        native = dict(key, native_modules=names)
        with self.header_modules(module_map, native, arguments) as inputs:
            if inputs:
                yield inputs
                return
            self.report("Building native Editor PCM: " + ", ".join(names))
            progress = getattr(self, "pcm_progress", None)
            if progress is None:
                yield inputs
            else:
                def announce(written, total, active):
                    progress.publish("pcm", self.report, written=written, total=total, active=active)
                with observe_modules(arguments, native, inputs, announce):
                    yield inputs
                progress.publish("verify", self.report)


def editor_headers(index, node, source):
    """Resolve the fixed includes in compiler order. A shadow must not become a native PCM."""
    roots = [source.parent, *(Path(p) for key in ("include_dirs", "system_include_dirs") for p in node[key])]
    matches = []
    for owner, spelling in HEADERS:
        path = next((root / spelling for root in roots if (root / spelling).is_file()), None)
        if path:
            path = path.resolve(strict=True)
            entry = index.native_header(path)
            directory = Path(index.modules[owner]["Directory"]) if owner in index.modules else None
            if (entry and entry["module"] == owner and entry["include"] == spelling
                    and directory and directory.is_dir() and path.is_relative_to(directory.resolve(strict=True))):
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
    pins, names = set(), set()
    for path in map(Path, env["pcm"]):
        if path.suffix != ".pcm" or not path.is_absolute() or not path.is_file():
            raise ValueError(f"Unbound or missing native PCM: {path}")
        name = path.stem.split("-")[0]
        if not name or name in names:
            raise ValueError(f"Duplicate or invalid native PCM name: {name}")
        names.add(name)
        pins.add(f"-fmodule-file={name}={path}")
    bindings = [a for a in args if a.startswith("-fmodule-file")]
    if len(bindings) != len(pins) or set(bindings) != pins:
        raise ValueError("Unbound PCM or bindings outside the verified generation")
    libs = {p.name.casefold() for p in map(Path, env["libraries"]) if p.is_absolute() and p.is_file()}
    for name in modules:
        if f"UnrealEditor-{name}.lib".casefold() not in libs:
            raise ValueError(f"Missing Editor import library for {name}")
