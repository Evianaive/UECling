"""Resolve SBP dependencies against the current Editor target without rebuilding its PCM graph."""

from collections import deque
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from functools import lru_cache
import json
import os
from pathlib import Path
import re
import stat

from ResolveUeModules import MissingPublicHeader

# SBP accepts literal includes before UCLASS. The editor has already stripped
# ScriptBlueprint/... asset imports and collected the peers' native prefixes.
_PREFIX = re.compile(r'/\*.*?\*/|//[^\r\n]*|#\s*include\s*(?:"([^"\r\n]+)"|<([^>\r\n]+)>)', re.S)


def includes(text):
    for match in _PREFIX.finditer(text):
        spelling = match[1] or match[2]
        if spelling:
            path = Path(spelling)
            if not path.anchor and ".." not in path.parts and path.suffix.lower() in {".h", ".hpp", ".hxx", ".inl", ".hh"}:
                yield path.as_posix()


def _base(index, base):
    """Use reflected identity for a parent, never pick an unrelated namesake."""
    path = base["class"]
    module = path.removeprefix("/Script/").partition(".")[0]
    spelling = Path(base["header"])
    if (not path.startswith("/Script/") or module not in index.modules or spelling.anchor or
            ".." in spelling.parts or spelling.suffix.lower() != ".h"):
        raise ValueError(f"SBP parent {path} is not in this Editor target ({spelling}). Rebuild the Editor target.")
    data = index.modules[module]
    directory = Path(data["Directory"])
    for folder in data["PublicIncludePaths"]:
        header = Path(folder) / spelling
        if (header.is_relative_to(directory) and header.is_file() and
                index.headers.get(header, module) == module):
            return module, header
    # UE's class wizard can put a game class directly in Source/<Module>.
    # UHT then lists the file as private, even though UBT exports Source.
    # Accept only this exact reflected header, never add a Private directory.
    header = directory / spelling
    if (len(spelling.parts) == 1 and directory.parent in map(Path, data["PublicIncludePaths"]) and
            header.is_file() and any(m["Name"] == module and header in map(Path, m.get("PrivateHeaders", ()))
                                     for m in index.manifest["Modules"])):
        return module, header
    raise ValueError(f"No public header '{spelling}' for SBP parent {path} in this Editor target")


def _link_modules(index, direct, standard):
    # Stop AT a built-in module. A plugin can also link a library that is
    # indirectly used by Engine, but absent from the Worker's own imports.
    seen = set(standard)
    pending = deque(direct)
    while pending:
        name = pending.popleft()
        if name in seen:
            continue
        seen.add(name)
        if name in direct or name in index.binaries:
            yield name
        pending.extend(index.modules[name]["PublicDependencyModules"])


def _visible_owner(index, root, header):
    entry = index.native_header(header)
    if entry:
        return entry["module"]
    if header in index.headers:
        return index.headers[header]
    # UBT may expose a custom public include directory, or expose the
    # same Source directory for several modules. Never guess by JSON order.
    owners = index.roots.get(root, ())
    local = [name for name in owners if header.is_relative_to(index.modules[name]["Directory"])]
    if len(local) == 1:
        return local[0]
    if len(owners) == 1:
        return next(iter(owners))
    return None


def _visible_roots(roots, spellings, search=None, *, expanded=False):
    """Reuse the guarded part of a search, never an unchecked trailing root."""
    names = tuple(spellings)
    if len(names) < 8 or len(roots) < 64 or not hasattr(search, "guarded_prefix"):
        return _probe(roots, names)
    prefix = search.guarded_prefix(roots)
    if not prefix:
        return _probe(roots, names)
    key = (tuple(str(root) for root in roots[:len(prefix)]), names)
    previous = search.visible.get(expanded)
    if previous and previous[0] == key and all(a is b for a, b in zip(prefix, previous[1])):
        first = previous[2]
    else:
        errors = []
        first = _probe(roots[:len(prefix)], names, errors)
        if not errors:
            search.visible[expanded] = (key, prefix, first)
    missing = [name for name in names if first[name] is None]
    if not missing or len(prefix) == len(roots):
        return first.copy()
    return {**first, **_probe(roots[len(prefix):], missing)}


def _probe(roots, names, errors=None):
    # Both callers provide normalized relative include spellings. Build the
    # directory prefix once, rather than a new Path for each negative lookup.
    dirs = [(root, os.path.join(str(root), "")) for root in roots]

    def find(name):
        relative = name.replace("/", os.sep)
        for root, prefix in dirs:
            try:
                if stat.S_ISREG(os.stat(prefix + relative).st_mode):
                    return root
            except (FileNotFoundError, NotADirectoryError):
                continue
            except OSError:
                if errors is not None:
                    errors.append(name)
                # Preserve pathlib's handling of inaccessible and unusual paths.
                if (root / name).is_file():
                    return root
        return None

    if len(names) >= 8 and len(dirs) >= 64:
        # Probe independent names only. Module ownership, journal updates and
        # diagnostics stay on the calling thread, in the original order.
        with ThreadPoolExecutor(max_workers=4) as pool:
            return dict(zip(names, pool.map(find, names)))
    return {name: find(name) for name in names}


@lru_cache(maxsize=8)
def _search_paths(ordered):
    return tuple(map(Path, ordered))


def bind(context, request, index, search, standard, report, *, resolved_headers=None, cache=None):
    """Add the missing public compile/link inputs to a copy of ONE validated environment.

    Keep the original PCM list, module map, flags and header order. In particular
    the added headers stay textual unless the chosen map already owns them.
    """
    args = list(context["arguments"])
    regular = [path for flag, path in zip(args, args[1:]) if flag == "-I"]
    system = [path for flag, path in zip(args, args[1:]) if flag == "-isystem"]
    roots = _search_paths(tuple(regular + system))
    parents = {}
    for base in request["bases"]:
        spelling = Path(base["header"]).as_posix()
        hit = _base(index, base)
        if hit != parents.setdefault(spelling, hit):
            raise ValueError(f"Conflicting native SBP parent headers for {spelling}")
    resolved = {}
    spellings = dict.fromkeys([*parents, *includes(request["includes"])])
    visible_roots = _visible_roots(roots, (name for name in spellings if name not in parents), search)
    for spelling in spellings:
        if spelling in parents:
            resolved[spelling] = parents[spelling]
            continue
        # Respect the original search order, including project-only and system
        # headers. A visible public header may still lack its import library.
        found = visible_roots[spelling]
        if found is not None:
            visible = found / spelling
            owner = _visible_owner(index, found, visible)
            if owner:
                resolved[spelling] = owner, visible
            continue
        try:
            item = search.owner(index, spelling)
        except MissingPublicHeader:
            # Local script/system files and typos remain Clang's responsibility.
            continue
        resolved[spelling] = item["module"], Path(item["header"])

    direct = sorted({name for name, _ in resolved.values() if name not in standard})
    node = dict(arguments=args, include_dirs=regular, system_include_dirs=system)
    counts = len(regular), len(system)
    # Reuse only roots covered by this request's verified inventory.
    # An adopted file package has its own cache and still probes directly.
    if cache is None:
        index.expand(node, direct)
    else:
        index.expand(node, direct, native_search=search, cache=cache)
    for name, header in parents.values():
        if header.parent == Path(index.modules[name]["Directory"]) and header.parent not in map(Path, regular):
            regular.append(str(header.parent))
    for flag, paths, count in (("-I", regular, counts[0]), ("-isystem", system, counts[1])):
        for folder in paths[count:]:
            args.extend([flag, Path(folder).as_posix()])

    expanded = _search_paths(tuple(regular + system))
    # Newly inserted -I paths can shadow a system header found above.
    final_roots = _visible_roots(expanded, resolved, search, expanded=True)
    for spelling, (name, expected) in resolved.items():
        root = final_roots[spelling]
        actual = root / spelling if root is not None else None
        if actual != expected:
            raise ValueError(f"SBP header conflict for {name}: {spelling} resolved to {actual}, expected {expected}")
    if resolved_headers is not None:
        resolved_headers.update(resolved)
    if not direct and args == context["arguments"]:
        return dict(context, script_modules=[])
    libraries = list(context["libraries"])
    linked = {Path(lib) for lib in libraries}
    for name in _link_modules(index, direct, standard):
        library = index.library(name, search=search if hasattr(search, "library_candidates") else None)
        if Path(library) not in linked:
            linked.add(Path(library))
            libraries.append(library)
    identity = context["identity"]
    if args != context["arguments"] or libraries != context["libraries"]:
        identity = sha256(json.dumps([identity, args, libraries], separators=(",", ":")).encode()).hexdigest()
    report("SBP public modules=" + ",".join(direct) + f" additional_libraries={len(libraries)-len(context['libraries'])}")
    return dict(context, arguments=args, libraries=libraries, identity=identity, script_modules=direct)
