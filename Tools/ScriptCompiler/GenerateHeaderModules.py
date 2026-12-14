"""Generate a candidate Clang module map for a sampled UE target."""
import argparse
from collections import deque
import json
from pathlib import Path
import re


def textual_reason(path):
    name = path.name
    if path.suffix.lower() != ".h" or name.endswith(".generated.h"):
        return "implementation or generated include"
    if re.match(r"^(Allow|Hide|PreWindows|PostWindows|Push|Pop)", name):
        return "preprocessor state"
    source = path.read_text(encoding="utf-8-sig", errors="replace")
    if re.search(r"\bHEADER_UNIT_(SKIP|UNSUPPORTED)\b", source):
        return "header unit marker"
    if not re.search(r"^\s*#\s*pragma\s+once\b", source, re.M):
        return "no pragma once"
    return None


def public_dependencies(modules, names):
    pending = deque(names)
    seen = set()
    while pending:
        name = pending.popleft()
        if name not in seen:
            seen.add(name)
            yield name
            pending.extend(modules[name]["PublicDependencyModules"])


def trace_includes(trace):
    yield from parse_includes(trace.read_text(encoding="utf-8", errors="replace"))


def parse_includes(text, *, resolve_parents=False):
    for line in text.splitlines():
        match = re.fullmatch(r"(\.+) (.+)", line)
        if match:
            path = Path(match[2])
            # A successful Clang script scan may retain relative includes
            # such as Widgets/../Base.h. Resolve only real absolute inputs.
            # Do not relax module-map traces or unresolved include lookup.
            if resolve_parents and path.is_absolute() and ".." in path.parts:
                path = path.resolve(strict=True)
            if not path.is_absolute() or ".." in path.parts:
                raise ValueError(f"Use absolute, normalized include paths: {path}")
            yield len(match[1]), path


def generate(target, modules, traces, *, with_ue_reflection=None, transitive=False):
    """Use Clang -H -fshow-skipped-includes from a textual compile, without PCH."""
    selected = {}
    roots = {}
    for name in modules:
        if not re.fullmatch(r"[A-Za-z_]\w*", name) or name in selected:
            raise ValueError(f"Invalid or duplicate module {name}")
        entry = target["Modules"][name]
        if entry["Type"] != "CPlusPlus":
            raise ValueError(f"Expected C++ module {name}")
        directory = Path(entry["Directory"])
        for root in map(Path, entry["PublicIncludePaths"]):
            if root.parent == directory and root.name in {"Public", "Classes"}:
                if root in roots:
                    raise ValueError(f"Ambiguous ownership of {root}")
                roots[root] = name
        selected[name] = entry

    deps = {}
    for name, entry in selected.items():
        # A public header may include a module that is only reachable through
        # another public dependency. Do not expose the private search paths.
        allowed = (public_dependencies(target["Modules"], [name]) if transitive
                   else entry["PublicDependencyModules"])
        deps[name] = sorted((set(allowed) & selected.keys()) - {name})
    candidates = {name: {} for name in selected}
    for trace in traces:
        stack = [None]
        for depth, path in trace_includes(trace):
            if depth > len(stack):
                raise ValueError(f"Missing include parent in {trace} at depth {depth} for {path}")
            del stack[depth:]
            parent = stack[-1]
            owner = next((roots[p] for p in path.parents if p in roots), None)
            # Keep the consumer through intermediary generated and unmapped headers.
            stack.append(owner or parent)
            if owner and (not parent or owner in deps[parent]):
                candidates[owner].setdefault(path, set()).add(parent or "<TU>")

    if with_ue_reflection is None:
        with_ue_reflection = "CoreUObject" in selected
    if with_ue_reflection:
        # A trace of handwritten sources alone can leave TextProperty.h
        # outside the PCM that owns Class.h. On the MS ABI a later textual
        # UStruct redeclaration can then lack the member-pointer ABI attribute.
        public = next((root for root, name in roots.items()
                       if name == "CoreUObject" and root.name == "Public"), None)
        if public is None:
            raise ValueError("UE reflection requires CoreUObject with a Public include root")
        # The single-class defaults path also instantiates templates from
        # these headers. Keep the actual registration prelude in the same
        # module as Class.h, including on projects that never include UMG.
        for filename in ("GeneratedCppIncludes.h", "GarbageCollection.h", "Reload.h",
                         "PropertyAccessUtil.h", "UObjectHash.h"):
            header = public / "UObject" / filename
            if filename != "GeneratedCppIncludes.h" and not header.is_file():
                continue
            if not header.is_file() or textual_reason(header):
                raise ValueError(f"Missing or ineligible UE reflection header: {header}")
            candidates["CoreUObject"].setdefault(header, set()).add("<UE reflection>")

    lines = []
    entries = {}
    excluded = {}
    for name, paths in candidates.items():
        lines.append(f"module UE{name} {{")
        lines.extend(f"  use UE{other}" for other in deps[name])
        entries[name] = {}
        for path, parents in paths.items():
            reason = textual_reason(path)
            if reason:
                excluded[path.as_posix()] = reason
                continue
            entries[name][path.as_posix()] = sorted(parents)
            lines.append(f'  header "{path.as_posix()}"')
        if not entries[name]:
            raise ValueError(f"No eligible public includes for {name}")
        lines.extend(["  export *", "}"])
    info = dict(target=target["Name"], platform=target["Platform"],
                configuration=target["Configuration"], public_dependencies=deps,
                entries=entries, textual=excluded)
    return "\n".join(lines) + "\n", info


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ubt", type=Path, required=True, help="UBT JsonExport target file")
    parser.add_argument("--modules", nargs="+", required=True)
    parser.add_argument("--traces", type=Path, nargs="+", required=True)
    parser.add_argument("--transitive", action="store_true",
                        help="Also consider observed includes of transitively public modules")
    reflection = parser.add_mutually_exclusive_group()
    reflection.add_argument("--with-ue-reflection", action="store_true", default=None,
                            help="Require CoreUObject and its reflection header (automatic with CoreUObject)")
    reflection.add_argument("--without-ue-reflection", dest="with_ue_reflection", action="store_false",
                            help="Use only observed entries for module boundary experiments")
    parser.add_argument("--output", type=Path, required=True, help="module.modulemap")
    args = parser.parse_args()
    target = json.loads(args.ubt.read_text(encoding="utf-8-sig"))
    mapping, report = generate(target, args.modules, args.traces,
                               with_ue_reflection=args.with_ue_reflection, transitive=args.transitive)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    for path, content in [(args.output, mapping),
                          (args.output.with_suffix(".owners.json"), json.dumps(report, indent=2) + "\n")]:
        data = content.encode("utf-8")
        if not path.exists() or path.read_bytes() != data:
            tmp = path.with_suffix(path.suffix + ".tmp")
            tmp.write_bytes(data)
            tmp.replace(path)


if __name__ == "__main__":
    main()
