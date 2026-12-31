"""Build a Clang header-module graph from text-mode Clang include traces.

A graph node is one logical module. Each strongly connected component maps
to one top-level Clang module. Its members can still own separate UE DLLs.
The graph does not own UBT import libraries or change a UE module's ABI.
"""
from collections import defaultdict
from functools import lru_cache
from hashlib import sha256
from pathlib import Path
import re

from GenerateHeaderModules import parse_includes


def identifier(name):
    if not re.fullmatch(r'[A-Za-z_]\w*', name, re.ASCII):
        raise ValueError(f"Unsafe Clang module name: {name!r}")
    return name


def header_name(path):
    spelling = Path(path).as_posix()
    if '"' in spelling or any(ord(c) < 32 for c in spelling):
        raise ValueError(f"Unrepresentable module header: {path!r}")
    return spelling


def components(graph):
    """Deterministic, iterative Kosaraju. No recursion limit on a large target."""
    reverse = {key: [] for key in graph}
    for key, children in graph.items():
        for child in children:
            reverse[child].append(key)

    seen, finish = set(), []
    for key in sorted(graph):
        if key in seen:
            continue
        stack = [(key, False)]
        while stack:
            node, closing = stack.pop()
            if closing:
                finish.append(node)
            elif node not in seen:
                seen.add(node)
                stack.append((node, True))
                stack.extend((n, False) for n in sorted(graph[node], reverse=True) if n not in seen)

    groups = []
    while finish:
        root = finish.pop()
        if root not in seen:
            continue
        seen.remove(root)
        members, stack = [], [root]
        while stack:
            node = stack.pop()
            members.append(node)
            for source in reverse[node]:
                if source in seen:
                    stack.append(source)
                    seen.remove(source)
        groups.append(sorted(members))
    return sorted(groups)


class IncludeGraph:
    """Keep exact parent/child edges, including repeated #pragma once visits."""

    def __init__(self):
        self.includes = defaultdict(dict)
        self.roots = {}
        self.files = {}

    def add(self, trace, source):
        if re.search(r'(?m)^.*(?:fatal )?error: ', trace):
            raise ValueError(f"Failed include scan: {source}")
        stack = []
        for depth, path in parse_includes(trace, resolve_parents=True):
            if depth > len(stack) + 1:
                raise ValueError(f"Missing include parent at depth {depth}: {source}")
            del stack[depth - 1:]
            if stack:
                self.includes[stack[-1]].setdefault(path, str(source))
            else:
                self.roots.setdefault(path, str(source))
            self.files.setdefault(path, None)
            stack.append(path)
        if not stack:
            raise ValueError(f"Empty include scan: {source}")

    def boundaries(self, owners):
        """Only promote entry points and edges crossing a public ownership boundary.

        An unmapped header can sit between a public header and its true
        dependency. Follow it under every incoming owner, even if the compiler
        skipped its second visit due to a header guard.
        """
        found = defaultdict(dict)
        seen = set()
        stack = [(None, h) for h in reversed(self.roots)]
        while stack:
            parent, h = stack.pop()
            if (parent, h) in seen:
                continue
            seen.add((parent, h))
            name = owners.get(h, parent)
            if name != parent:
                found[name].setdefault(h, None)
            stack.extend((name, p) for p in reversed(self.includes.get(h, {})))
        return {k: list(v) for k, v in sorted(found.items())}

    def dependencies(self, entries):
        """Compute edges through textual headers. Keep one witness per pair."""
        by_file = {}
        for name, headers in entries.items():
            identifier(name)
            if not headers:
                raise ValueError(f"Empty module {name}")
            for header in headers:
                h = Path(header)
                if h in by_file:
                    raise ValueError(f"Duplicate module ownership of {h}")
                by_file[h] = name

        witnesses = {}
        edges = {k: set() for k in entries}
        for name, headers in sorted(entries.items()):
            seen = set()
            pending = [Path(h) for h in reversed(headers)]
            while pending:
                parent = pending.pop()
                if parent in seen:
                    continue
                seen.add(parent)
                for dest, source in self.includes.get(parent, {}).items():
                    other = by_file.get(dest)
                    if other is None or other == name:
                        pending.append(dest)
                    else:
                        edges[name].add(other)
                        witnesses.setdefault((name, other), dict(
                            caller=parent.as_posix(), include=dest.as_posix(), trace=source))
        return edges, witnesses

    def pinned_dependencies(self, entries, visible, providers):
        """Follow textual includes up to a *previously visible* base PCM.

        Its module map may declare only a few entry points. A guarded header
        reached through them is also part of that PCM even if the preprocessor
        skips its next visit. Do not give an earlier header a future import.
        """
        boundary = {Path(h): n for n, paths in entries.items() for h in paths}
        by_path = defaultdict(set)
        for pin, headers in providers.items():
            for h in headers:
                if h in self.files and h not in boundary:
                    by_path[h].add(pin)
        result = {}
        for name, headers in entries.items():
            earlier = visible.get(name, ())
            if not earlier:
                continue
            seen, found = set(), {}
            pending = list(reversed([Path(h) for h in headers]))
            while pending:
                path = pending.pop()
                if path in seen or boundary.get(path, name) != name:
                    continue
                seen.add(path)
                if path in by_path:
                    provider = next((p for p in earlier if p in by_path[path]), None)
                    if provider:
                        found.setdefault(provider, path.as_posix())
                        continue
                pending.extend(reversed(self.includes.get(path, {})))
            if found:
                result[name] = {p: found[p] for p in earlier if p in found}
        return result

    def plan(self, entries, *, prefix="UE", group_prefix=None):
        edges, evidence = self.dependencies(entries)
        groups = components(edges)
        plan = make_plan(entries, groups, prefix, edges, evidence, group_prefix=group_prefix)
        # The PCM name depends only on membership, but a legal preprocessing
        # order is significant. Don't alphabetize the headers inside a cycle.
        order = {p: i for i, p in enumerate(self.files)}
        def rank(member):
            return min(order.get(Path(h), len(order)) for h in entries[member])
        plan["order"] = {k: sorted(v, key=rank) for k, v in plan["modules"].items()}
        return plan


def make_plan(entries, groups, prefix, edges=None, evidence=None, *, group_prefix=None):
    """Retain logical names for macro and library lookup. Never join binaries."""
    identifier(prefix)
    mapping, modules = {}, {}
    for members in groups:
        if (not isinstance(members, list) or not members
                or any(not isinstance(m, str) for m in members) or sorted(members) != members):
            raise ValueError("Invalid module component")
        if len(members) == 1:
            name = prefix + members[0]
        else:
            token = sha256('\0'.join(members).encode()).hexdigest()[:16]
            name = (group_prefix or prefix) + 'Group_' + token
        identifier(name)
        if name in modules:
            raise ValueError(f"Colliding module name {name}")
        modules[name] = members
        for member in members:
            identifier(member)
            if member in mapping:
                raise ValueError(f"Duplicate member {member}")
            mapping[member] = name
    if entries.keys() != mapping.keys():
        raise ValueError("Module graph and logical entries differ")
    return dict(modules=modules, owner_to_pcm=mapping,
                cycles=[g for g in groups if len(g) > 1],
                edges=[dict(source=a, target=b, **evidence[a, b])
                       for a, children in sorted((edges or {}).items()) for b in sorted(children)])


def imports_from_graph(plan):
    """Request only providers observed on an edge of the condensed DAG."""
    physical = plan['owner_to_pcm']
    imports = defaultdict(list)
    for edge in plan['edges']:
        user, provider = edge['source'], edge['target']
        if physical[user] != physical[provider]:
            imports[user].append(physical[provider])
    return dict(imports)


def render(entries, plan, folder, *, style='flat', wrappers=True,
           header_sizes=True, imports=None):
    """Return a map and its generated entry headers. No file system writes.

    One synthetic first header per physical group includes all its entries in
    observed order. Clang 22 may hide an import made by a later sibling header
    before delayed template instantiation. Keep the individual headers listed
    too, so #include spelling still resolves to the right Clang module. A
    child module is a visibility boundary even inside the same PCM. Keep
    strongly connected headers in a shared scope unless explicitly requested.
    """
    if style not in ('submodules', 'explicit', 'flat'):
        raise ValueError(f"Unknown module grouping {style}")
    lines, generated = [], {}
    imports = imports or {}
    folder = Path(folder)

    @lru_cache(None)
    def header(path):
        name = header_name(path)
        size = f' {{ size {Path(path).stat().st_size} }}' if header_sizes else ''
        return f'header "{name}"{size}'

    for name, members in plan['modules'].items():
        group = plan.get('order', {}).get(name, members)
        if sorted(group) != sorted(members):
            raise ValueError(f"Bad member order for {name}")
        lines.append(f'module {identifier(name)} {{')
        nested = len(group) > 1 and style != 'flat'
        for batch in ([[n] for n in group] if nested else [group]):
            indent = '  '
            if nested:
                explicit = 'explicit ' if style == 'explicit' else ''
                lines.append(f'  {explicit}module UE{identifier(batch[0])} {{')
                indent += '  '
            files = [p for n in batch for p in entries[n]]
            if any(not Path(p).is_absolute() for p in files):
                raise ValueError(f"Expected absolute module inputs for {name}")
            pre = list(dict.fromkeys(m for n in batch for m in imports.get(n, ())))
            if pre or (wrappers and len(files) > 1):
                entry = name + ('.' + batch[0] if nested else '') + '.entry.h'
                body = ''
                if pre:
                    # Keep the base import before ANY child of the first header,
                    # including when that first header is an aggregate.
                    prelude = entry.removesuffix('.entry.h') + '.imports.h'
                    generated[folder / prelude] = ''.join(
                        f'#pragma clang module import {identifier(m)}\n' for m in pre)
                    # All generated lookups are absolute. The inventory of
                    # project roots does not cover this generation directory.
                    body = f'#include "{header_name(folder / prelude)}"\n'
                if wrappers:
                    body += ''.join(f'#include "{header_name(p)}"\n' for p in files)
                generated[folder / entry] = body
                lines.append(f'{indent}header "{entry}"')
            lines.extend(indent + header(p) for p in files)
            if nested:
                lines.extend(['    export *', '  }'])
        lines.extend(['  export *', '}'])
    return '\n'.join(lines) + '\n', generated
