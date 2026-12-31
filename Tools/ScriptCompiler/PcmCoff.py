"""Bounded Win64 COFF readers for compiler-generated PCM companions only.

Keep the type companion non-executable. Method companions must independently
match every selected definition in the consumer that was built without reuse.
"""
from hashlib import sha256
from struct import pack, unpack_from


def require(ok, message="Unsupported PCM companion object"):
    if not ok:
        raise ValueError(message)


def headers(data):
    machine, count, _, symbols, total, opt, _ = unpack_from("<HHIIIHH", data)
    require(machine == 0x8664 and 0 < count < 0xffff and not opt)
    require(20 + 40 * count <= symbols and symbols + 18 * total + 4 <= len(data))
    strings = symbols + 18 * total
    length, = unpack_from("<I", data, strings)
    require(length >= 4 and strings + length <= len(data))
    sections = []
    for i in range(count):
        name, _, _, size, start, rel, _, nr, _, flags = unpack_from("<8sIIIIIIHHI", data, 20 + 40 * i)
        require((not start or start + size <= symbols) and nr != 65535 and rel + nr * 10 <= symbols)
        name = name.rstrip(b"\0")
        if name.startswith(b"/"):
            offset = int(name[1:])
            require(4 <= offset < length)
            name = data[strings + offset:data.index(b"\0", strings + offset, strings + length)]
        sections.append((name, size, start, rel, nr, flags))
    return sections, symbols, total


def type_records(raw):
    """Drop only an isolated, terminal CodeView build-command record.

    Compiler paths include per-run UUIDs. They are not type information, and
    no S_BUILDINFO survives in a type-only companion. Require the exact five
    argument form and a self-contained suffix. Preserve every other record
    byte for byte, including all source locations of the type definitions.
    """
    require(raw[:4] == b"\x04\0\0\0")
    positions = []
    at = 4
    while at < len(raw):
        length, kind = unpack_from("<HH", raw, at)
        require(length >= 2 and not (length + 2) % 4)
        positions.append((at, kind))
        at += length + 2
    require(at == len(raw) and positions)
    pos, last = positions[-1]
    if last != 0x1603 or len(raw) - pos != 28:  # LF_BUILDINFO
        return raw
    count, *ids = unpack_from("<H5I", raw, pos + 4)
    first = min(ids) - 0x1000
    if count != 5 or first <= 0 or set(ids) != set(range(min(ids), 0x1000 + len(positions) - 1)):
        return raw
    prefix = raw[:positions[first][0]]
    for index in set(ids):
        at, kind = positions[index - 0x1000]
        if (kind != 0x1605 or raw[at + 4:at + 8] != bytes(4)  # LF_STRING_ID, no parent
                or pack("<I", index) in prefix):
            return raw
    return prefix


def type_object(data):
    # A .debug$T section has no relocations or references to the helper functions.
    # Retain its exact indices, including CodeView ID records. Rebuild just the
    # section symbol and its auxiliary record, without copying code or directives.
    rows = [row for row in headers(data)[0] if row[0] == b".debug$T"]
    require(len(rows) == 1)
    name, size, start, _, nr, flags = rows[0]
    require(start and not nr and flags == 0x42300040)
    raw = type_records(data[start:start + size])
    size = len(raw)
    return (pack("<HHIIIHH", 0x8664, 1, 0, 60 + size, 2, 0, 0)
            + pack("<8sIIIIIIHHI", name, 0, 0, size, 60, 0, 0, 0, 0, flags)
            + raw + pack("<8sIhHBB", name, 0, 1, 0, 3, 1)
            + pack("<IHHIhBBhI", size, 0, 0, 0, 1, 0, 0, 0, 4))


def methods(data, wanted, *, provider=False):
    """Compare code, relocation offsets/kinds and the referenced literal bytes.

    Only the reviewed leaf math methods qualify. Reject other external calls,
    mutable data, static initializers, TLS and additional function definitions.
    """
    sections, base, total = headers(data)
    strings = base + total * 18
    symbols, entries, exports = {}, {}, {}
    index = 0
    while index < total:
        at = base + 18 * index
        name, value, section, kind, storage, extra = unpack_from("<8sIhHBB", data, at)
        if name[:4] == bytes(4):
            offset = strings + int.from_bytes(name[4:], "little")
            require(strings + 4 <= offset < len(data))
            name = data[offset:data.index(b"\0", offset)]
        name = name.rstrip(b"\0").decode("utf-8")
        symbols[index] = (name, value, section, storage)
        if storage == 2 and section > 0:
            require(section <= len(sections))
            if name in wanted:
                require(not value and kind == 32 and name not in entries)
                entries[name] = sections[section - 1]
            if provider:
                require(name in wanted or name.startswith("__xmm@"))
                exports[name] = section
        elif provider and storage == 2 and section == 0:
            require(name == "_fltused" and not value)
        index += 1 + extra
    require(index == total and entries.keys() == set(wanted))
    if provider:
        for i, (name, size, _, _, _, flags) in enumerate(sections, 1):
            if not size:
                continue
            require(name in (b".text", b".xdata", b".pdata", b".rdata", b".debug$S",
                             b".debug$T", b".drectve", b".llvm_addrsig"))
            require(not (flags & 0x80000000))
            if flags & 0x20:
                require(name == b".text" and i in exports.values())
    result = {}
    for symbol, (name, size, start, rel, nr, flags) in entries.items():
        require(name == b".text" and size and start and flags & 0x1000)
        h = sha256(data[start:start + size])
        for j in range(nr):
            at, target, kind = unpack_from("<IIH", data, rel + 10 * j)
            literal, value, section, storage = symbols[target]
            require(at < size and literal.startswith("__xmm@") and not value and storage == 2)
            require(0 < section <= len(sections))
            n, length, ptr, _, nrel, attr = sections[section - 1]
            require(n == b".rdata" and length == 16 and ptr and not nrel and not attr & 0x80000000)
            h.update(pack("<IH", at, kind) + literal.encode() + data[ptr:ptr + length])
        result[symbol] = h.hexdigest()
    return result
