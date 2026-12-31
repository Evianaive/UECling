"""NOENTRY links for the optional Win64 method producer.

Only direct imports from the existing link closure are eligible. Never discover
a DLL from PATH or insert a new library into the full project's link.
"""
from struct import error as StructError

from BuildIncremental import write_response
from PcmCoff import headers
from Win64UeImports import library_imports
from .Source import require


MEMORY = {b"memset", b"memcpy", b"memmove", b"memcmp"}


def link_changes(reload, name, base, libraries):
    """One immutable base plus a self-contained delta, also restorable on startup."""
    build = reload.build
    reload.method_libraries = libraries
    dependencies = [*base.values(), *reload.method_patches, *libraries, *build.global_inputs]
    key = dict(version=2, directory=str(build.directory), paths=list(map(str, dependencies)),
               units=reload.units, inputs=build.snapshot(dependencies))

    def produce(folder):
        # Keep each pair in one directory for the runtime's sibling check.
        # The GUID is new even if the base is already mapped in an editor.
        return reload.link(folder, "-" + folder.name, image_dir=base["dll"].parent), dependencies

    patch = build.action("link-changes-" + name, key, produce)
    reload.separate_image = True
    return {**base, **patch}


def externals(obj):
    """Only the small, normal AMD64 COFF emitted for a single method or helper."""
    data = obj.read_bytes()
    try:
        sections, offset, count = headers(data)
    except StructError as exc:
        raise ValueError("truncated method object") from exc
    require(not any(name.startswith((b".CRT", b".tls")) for name, *_ in sections),
            "initializers in a method patch")
    end = offset + count * 18
    names = set()
    while offset < end:
        if data[offset+16] == 2 and not any(data[offset+8:offset+14]):
            name = data[offset:offset+8]
            if name.startswith(b"\0" * 4):
                start = end + int.from_bytes(name[4:], "little")
                require(end + 4 <= start < len(data), "invalid external name")
                name = data[start:data.index(b"\0", start)]
            names.add(name.rstrip(b"\0"))
        offset += (1 + data[offset+17]) * 18
    require(offset == end, "invalid external record")
    return names


def _floating_support(build):
    # Clang may emit the COFF marker even if the final IR has no FP operations.
    # Avoid pulling in CRT startup code for an entry-less patch.
    def produce(folder):
        source = folder / "float.cpp"
        source.write_bytes(b'extern "C" { int _fltused = 0x9875; }\n')
        obj = folder / "float.obj"
        rsp = folder / "float.rsp"
        write_response(rsp, ["clang", "--no-default-config", "-nostdinc", "-c", source.as_posix(),
                             "-o", obj.as_posix()])
        build.run_worker("--compile-only", rsp, folder / "float.log")
        return {"support": obj}, build.global_inputs

    return build.action("method-float-support", {"version": 1, "tools": build.snapshot(build.global_inputs)},
                        produce)["support"]


def bind(build, objects, libraries):
    symbols = set().union(*(externals(p) for p in objects))
    imports = {name for name in symbols if name.startswith(b"__imp_?")}
    provided = {p for p in libraries if p.suffix.lower() == ".lib" and p.name.lower().startswith("unrealeditor-")}
    picked, expected = set(), set()
    if imports:
        candidates = {p: library_imports(p, build.file_hash(p)) for p in provided}
        for symbol in imports:
            matches = [p for p in provided if symbol in candidates[p]]
            require(len(matches) == 1, "missing or ambiguous import " + symbol.decode("ascii"))
            lib, = matches
            picked.add(lib)
            expected.add((lib.stem.lower() + ".dll", symbol[6:].decode("ascii")))
    if functions := symbols & MEMORY:
        crt = {p for p in libraries if p.name.lower() == "vcruntime.lib"}
        require(len(crt) == 1, "no matching runtime import library")
        picked.update(crt)
        expected.update(("vcruntime140.dll", f.decode("ascii")) for f in functions)
    if b"_fltused" in symbols:
        picked.add(_floating_support(build))
    return sorted(picked), expected


def verify_image(dll, imports, slots):
    """Refuse unexpected imports, initializers and exported functions before publication."""
    data = dll.read_bytes()

    def uint(at, width=4):
        require(0 <= at <= len(data)-width, "truncated method image")
        return int.from_bytes(data[at:at+width], "little")

    header = uint(60)
    opt = header + 24
    require(data[header:header+6] == b"PE\0\0\x64\x86" and uint(opt, 2) == 0x20b
            and uint(opt+16) == 0 and uint(opt+108) >= 14, "expected Win64 NOENTRY image")
    sections = opt + uint(header+20, 2)
    ranges = []
    for at in range(sections, sections + 40*uint(header+6, 2), 40):
        require(not data[at:at+8].startswith((b".tls", b".CRT")), "patch initializers")
        ranges.append((uint(at+12), uint(at+16), uint(at+20)))

    def offset(rva):
        for base, size, raw in ranges:
            if base <= rva < base + size:
                return raw + (rva - base)
        raise ValueError("invalid method image directory")

    def name(rva):
        at = offset(rva)
        return data[at:data.index(b"\0", at)].decode("ascii")

    d = opt + 112
    require(not uint(d+9*8, 8) and not uint(d+13*8, 8), "unexpected TLS or delay-load")
    actual = set()
    if uint(d+8):
        row = offset(uint(d+8))
        while uint(row+12):
            module = name(uint(row+12)).lower()
            thunk = offset(uint(row) or uint(row+16))
            while target := uint(thunk, 8):
                pair = module, name(target+2)
                require(pair not in actual, "duplicate method import")
                actual.add(pair)
                thunk += 8
            row += 20
    require(actual == imports, "unverified method imports")
    exports = offset(uint(d))
    require(uint(exports+20) == uint(exports+24) == len(slots), "unexpected patch export count")
    table = offset(uint(exports+32))
    actual_names = {name(uint(table + i*4)) for i in range(len(slots))}
    require(actual_names == {"UEClingDelta_" + s for s in slots}, "unexpected patch exports")
