"""Carry the last successful Win64 namespace checks across Editor restarts.

Only path inventories and include ownership cross the process boundary.
Every record starts in NativeSearch.old, so a new journal interval must
succeed before it can answer anything. The file never supplies content
digests for individual headers, compilation inputs or linker outputs.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import sys

from HeaderJournal import MAX_INTERVAL
from ResolveUeModules import target_index


NAME = "native-search-v1.bin"
MAX_BYTES = 16 * 1024 * 1024
MAX_FILES = 200_000
MAX_KEYS = 4096
MAX_IDS = 250_000
_INVALID = (OSError, ValueError, TypeError, KeyError, IndexError, AttributeError, OverflowError, RecursionError)


def _stamp(build):
    tools = ("NativeSearch.py", "HeaderJournal.py", "BuildIncremental.py", "ResolveUeModules.py", "SearchSnapshot.py")
    digest = hashlib.sha256()
    for name in tools:
        digest.update(hashlib.sha256(Path(__file__).with_name(name).read_bytes()).digest())
    inputs = sorted((p, build.hashes[p]) for p in build.target_exports)
    if len(inputs) != 2:
        raise ValueError("Missing target exports")
    digest.update(json.dumps([sys.implementation.cache_tag, str(build.cache), str(build.directory), inputs]).encode())
    return digest.hexdigest()


def _encode(search, cache, index, stamp):
    roots, owners, count, identities = [], [], 0, 0
    if len(search.records) > MAX_KEYS:
        return None
    for key, (guard, result) in search.records.items():
        identities += sum(len(a) + len(b) for a, b in guard.values())
        if identities > MAX_IDS:
            return None
        masks = {d: [list(a), list(b)] for d, (a, b) in guard.items()}
        if key[0] is index:
            owners.append([key[1], masks, result])
        elif key[1] == cache and isinstance(key[0], Path):
            name = str(key[0])
            prefix = os.path.join(name, "")
            digest, regular = result
            count += len(regular)
            if count > MAX_FILES:
                return None
            if all(p.startswith(prefix) for p in regular):
                roots.append([name, masks, digest, [p[len(prefix):] for p in regular]])
    if roots or owners:
        body = json.dumps([stamp, search.cursors, roots, owners], separators=(",", ":")).encode()
        if len(body) <= MAX_BYTES:
            return hashlib.sha256(body).digest() + body
    return None


def _decode(raw, build, index, stamp):
    body = raw[32:]
    if len(body) > MAX_BYTES or hashlib.sha256(body).digest() != raw[:32]:
        raise ValueError("Invalid directory cache checksum")
    key, cursors, roots, owners = json.loads(body)
    if key != stamp or not isinstance(cursors, dict) or len(roots) + len(owners) > MAX_KEYS:
        raise ValueError("Directory cache target changed")
    for drive, cursor in cursors.items():
        if (not re.fullmatch(r"[a-zA-Z]:", drive) or cursor is not None and
                (not isinstance(cursor, list) or len(cursor) != 4 or not isinstance(cursor[0], str)
                 or any(type(n) is not int for n in cursor[1:]))):
            raise ValueError("Invalid directory cache cursor")

    identities = 0

    def guard(masks):
        nonlocal identities
        if not masks:
            raise ValueError("No journal evidence")
        result = {}
        for drive, (ancestors, children) in masks.items():
            identities += len(ancestors) + len(children)
            if identities > MAX_IDS:
                raise ValueError("Too many directory IDs")
            if (not cursors.get(drive) or not ancestors or not children
                    or any(type(n) is not int or not 0 < n < 1 << 64 for n in ancestors + children)):
                raise ValueError("Invalid journal evidence")
            result[drive] = set(ancestors), set(children)
        return result

    records, paths, count = {}, {}, 0
    for name, masks, digest, files in roots:
        root = Path(name)
        count += len(files)
        if (count > MAX_FILES or not root.is_absolute() or ".." in root.parts
                or root.is_relative_to(build.directory) or root.is_relative_to(build.cache)
                or set(masks) != {root.drive} or not re.fullmatch(r"[0-9a-f]{64}", digest)):
            raise ValueError("Invalid search root")
        prefix = os.path.join(name, "")
        if not isinstance(files, list) or any(not isinstance(f, str) or not f or ":" in f or
                                              f.startswith(("/", "\\")) or ".." in f.split("\\") for f in files):
            raise ValueError("Invalid regular file")
        records[root, build.cache] = guard(masks), (digest, {prefix + f for f in files})
        paths[name, build.cache] = root
    drives = {p.drive for p in index.roots}
    for spelling, masks, match in owners:
        relative = Path(spelling)
        if (not relative.name or relative.anchor or ".." in relative.parts or
                not isinstance(masks, dict) or not set(masks) <= drives):
            raise ValueError("Invalid include name or volume")
        if match == {}:
            if set(masks) == drives:
                raise ValueError("Missing header owner")
            # Only the covered volumes reported no match. The owner must
            # still be looked up on every other volume, even on a cache hit.
            records[index, spelling] = guard(masks), {}
            continue
        header = Path(match["header"])
        parent = header.parents[len(relative.parts) - 1]
        if (header.drive not in masks or parent / relative != header or match["module"] not in index.roots[parent]
                or match["include"] != spelling.replace("\\", "/") or match["uht"] != (header in index.headers)):
            raise ValueError("Invalid header owner")
        records[index, spelling] = guard(masks), match
    return cursors, records, paths


def _read(cache):
    with (cache / NAME).open("rb") as stream:
        return stream.read(MAX_BYTES + 33)


def prefetch(build, modules, search):
    """Parse candidates before the first job, without advancing the USN checkpoint."""
    if search.epoch:
        return 0
    search.prefetched_snapshot = None
    raw = _read(build.cache)
    index, stamp = target_index(build, modules), _stamp(build)
    candidate = _decode(raw, build, index, stamp)
    search.prefetched_snapshot = raw, index, stamp, candidate
    return len(candidate[1])


def resume(build, modules):
    """Called after NativeSearch.begin, inside the existing action cache lock."""
    search = build.native_search
    pending = getattr(search, "prefetched_snapshot", None)
    search.prefetched_snapshot = None
    if search.epoch != 1 or search.old or search.deltas or search.cursors:
        return
    try:
        # The prefetch ran without the action lock. Re-read under that lock,
        # including the bytes of the checkpoint and the identity of the ModuleIndex
        # used as a key in the owner map. Never trust a saved cursor as current.
        raw = _read(build.cache)
        index, stamp = target_index(build, modules), _stamp(build)
        if pending and pending[1] is index and pending[2] == stamp and pending[0] == raw:
            cursors, records, paths = pending[3]
            build.report("Reused prefetched directory candidates")
        else:
            cursors, records, paths = _decode(raw, build, index, stamp)
    except FileNotFoundError:
        return
    except _INVALID as error:
        build.report(f"Directory cache unavailable ({error}). Rechecking search paths.")
        return
    # Do not expose a partial read or attach an old inventory to a new cursor.
    search.saved_cursors = cursors.copy()
    search.old_cursors = cursors.copy()
    search.cursors, search.old, search.old_paths = cursors, records, paths
    build.report(f"Directory cache candidates={len(records)}")


def _current(search):
    # An unmodified startup does not have to serialize the inventory again.
    # Refresh a still valid checkpoint before the bounded USN interval fills.
    saved = getattr(search, "saved_cursors", {})
    drives = set()
    for key, (guard, _) in search.records.items():
        if key not in search.old or search.old[key][0] is not guard:
            return False
        drives.update(guard)
    for drive in drives:
        old, now = saved.get(drive), search.cursors.get(drive)
        if not old or not now or old[:3] != now[:3] or not 0 <= now[3] - old[3] < MAX_INTERVAL // 2:
            return False
    return True


def save(build, modules):
    """Called only at the end of a successful build, under the action lock."""
    search = build.native_search
    if _current(search):
        return
    path = build.cache / NAME
    tmp = path.with_suffix(".tmp")
    try:
        payload = _encode(search, build.cache, target_index(build, modules), _stamp(build))
        if payload is not None:
            tmp.write_bytes(payload)
            tmp.replace(path)
            search.saved_cursors = search.cursors.copy()
            build.report(f"Directory cache bytes={len(payload)}")
    except _INVALID as error:
        build.report(f"Directory cache was not saved ({error}).")
