"""Narrow Win64 import discovery for C++ bodies inside public UE headers.

The caller may invoke a template in module A whose implementation calls B.
Only consider an actual undefined C++ dllimport, a consumed public header
from B, and one matching import library in A's public dependency closure.
The linker still decides whether a reference is live and resolves its ABI.
"""
from functools import lru_cache
import json
from pathlib import Path
import struct
from weakref import ref


BIG_OBJ_MAGIC = bytes.fromhex("c7 a1 ba d1 ee ba a9 4b af 20 fa f6 6a a4 dc b8")


@lru_cache(maxsize=256)
def object_imports(path, digest):
    # Content digests are part of both cache keys. Never reuse symbol names
    # just because an object or archive kept its filename and timestamp.
    data = path.read_bytes()
    if len(data) < 20:
        return frozenset()
    if data[:4] == b"\0\0\xff\xff":
        if (len(data) < 56 or data[6:8] != b"\x64\x86" or struct.unpack_from("<H", data, 4)[0] < 2
                or data[12:28] != BIG_OBJ_MAGIC):
            return frozenset()
        start, count = struct.unpack_from("<II", data, 48)
        stride = 20  # ANON_OBJECT_HEADER_BIGOBJ has 32-bit section indices.
    elif data[:2] == b"\x64\x86":
        start, count = struct.unpack_from("<II", data, 8)
        stride = 18
    else:
        return frozenset()
    strings = start + count * stride
    if start < (56 if stride == 20 else 20) or strings + 4 > len(data):
        return frozenset()
    end = strings + struct.unpack_from("<I", data, strings)[0]
    if not strings + 4 <= end <= len(data):
        return frozenset()
    names = set()
    pos = start
    while pos < strings:
        # External symbol, undefined section, zero value and a long name.
        if (data[pos + stride - 2] == 2 and data[pos:pos + 4] == b"\0" * 4
                and not any(data[pos + 8:pos + stride - 4])):
            offset = struct.unpack_from("<I", data, pos + 4)[0]
            begin = strings + offset
            if offset >= 4 and data.startswith(b"__imp_?", begin, end):
                stop = data.find(b"\0", begin, end)
                if stop > begin:
                    names.add(data[begin:stop])
        pos += (1 + data[pos + stride - 1]) * stride  # Skip auxiliary records.
    return frozenset(names) if pos == strings else frozenset()


@lru_cache(maxsize=128)
def library_imports(path, digest):
    # COFF first linker member. No dependency on dumpbin or LLVM tools.
    with path.open("rb") as f:
        if f.read(8) != b"!<arch>\n":
            return frozenset()
        member = f.read(60)
        if (len(member) != 60 or member[:16].strip() != b"/" or member[58:] != b"\x60\n"
                or not member[48:58].strip().isdigit()):
            return frozenset()
        size = int(member[48:58])
        if not 4 <= size <= path.stat().st_size - 68:
            return frozenset()
        table = f.read(size)
    if len(table) != size:
        return frozenset()
    count = int.from_bytes(table[:4], "big")
    if count > (len(table) - 4) // 5:
        return frozenset()
    names = table[4 + count * 4:].split(b"\0", count)
    if len(names) != count + 1:
        return frozenset()
    return frozenset(n for n in names[:-1] if n.startswith(b"__imp_?"))


@lru_cache(maxsize=64)
def consumed_public_modules(index_ref, modules, inputs):
    # Cache only module names. The compiler's complete dependency list
    # and the immutable UBT/UHT index identify the search, not timestamps.
    # Avoid retaining old Editor target graphs when their exports change.
    index = index_ref()
    allowed = set(index.public_dependencies(modules)).difference(modules)
    found = set()
    for item in inputs:
        try:
            header = index.native_header(Path(item))
        except ValueError:
            continue  # Ambiguous header ownership is not link evidence.
        if header and header["module"] in allowed:
            found.add(header["module"])
    return tuple(sorted(found))


def record_pcm_owners(build, report):
    """Reverse a generated UE map for diagnostics, without adding link inputs."""
    contexts = getattr(build, "file_contexts", {})
    observed = {}
    seen = set()
    for key, entry in report.items():
        # A single-header plan appends a generated registrar as an alias
        # of its authored TU. Both have their own compiler dependency file.
        # Keep the authored report independent of OBJ completion order.
        alias = id(entry) in seen
        seen.add(id(entry))
        if key not in contexts or not entry.get("pcm_candidates"):
            continue
        mapping = build.path(entry["header_module_map"])
        owners = {"UE" + name: name for name in entry["pcm_candidates"]}
        if set(build.native_module_sets.get(mapping, ())) != owners.keys():
            continue
        context = json.loads(contexts[key].read_bytes())
        names = context.get("depfile_modules")
        if names is not None and set(names).issubset(owners):
            observed[key] = [owners[name] for name in names]
            if not alias:
                entry["depfile_pcm_modules"] = observed[key]
    return observed


def resolve_imports(build, index, report, link, objects):
    if index.target.get("Platform") != "Win64":
        return
    observed = record_pcm_owners(build, report)
    refs = {key: object_imports(objects[key], build.file_hash(objects[key]))
            for key in link["objects"] if key in report}
    missing = set().union(*refs.values())
    if not missing:
        return
    provided = {build.path(p) for p in link.get("libraries", []) if Path(p).suffix.lower() == ".lib"}
    for path in sorted(provided):
        missing.difference_update(library_imports(path, build.file_hash(path)))
        if not missing:
            return

    # PublicIncludePathModules, private module lists, and unrelated plugins
    # cannot by themselves introduce a new binary dependency.
    eligible = {}
    for key, symbols in refs.items():
        needed = missing.intersection(symbols)
        if not needed:
            continue
        inputs = tuple(build.actions["obj-" + key]["inputs"])
        for name in consumed_public_modules(ref(index), tuple(report[key]["modules"]), inputs):
            eligible.setdefault(name, set()).update(needed)
    matches = {}
    for name in sorted(eligible):
        if name not in index.binaries:
            continue
        try:
            path = build.path(index.library(name))
        except ValueError:
            continue  # Optional provider absent. Keep the original link diagnostic.
        if path in provided:
            continue
        build.binary_paths.add(path)
        for symbol in eligible[name].intersection(library_imports(path, build.file_hash(path))):
            matches.setdefault(symbol, []).append((name, path))

    # Keep direct/manual libraries authoritative. Never choose between
    # multiple candidates on the basis of UBT JSON or filesystem order.
    additions = {}
    for symbol, candidates in matches.items():
        if len(candidates) == 1:
            additions.setdefault(candidates[0], set()).add(symbol)
    for (name, path), symbols in sorted(additions.items()):
        for key, imports in refs.items():
            if not symbols.isdisjoint(imports) and name not in report[key].get("import_dependencies", ()):
                report[key].setdefault("import_dependencies", []).append(name)
        # Keep the header, public-closure and unique-symbol checks even
        # for an observed PCM. Textual includes remain valid providers.
        via_pcm = any(name in observed.get(k, ())
                      and not symbols.isdisjoint(refs[k]) for k in refs)
        detail = " [also in Clang PCM dependencies]" if via_pcm else ""
        build.report(f"UE C++ imports ({link['id']}): {name} ({len(symbols)} symbols){detail}")
        link.setdefault("libraries", []).append(str(path))
