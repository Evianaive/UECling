"""Check body edits against facts from the last *complete* Clang preprocessing.

A proof licenses only reuse of the include graph, never the object file. A
different macro use, an uncertain token boundary or an incomplete proof misses.
"""
import hashlib
import json
from pathlib import Path
import re


# Keep token boundaries intact. No suffixes, radix changes, digit separators,
# sign, exponent, user-defined literal or adjacent identifier are admitted.
_NUMBER = re.compile(rb"(?<![\w.$'])\b(?:0|[1-9][0-9]*)(?:\.[0-9]+)?(?![\w.$'])")
_IDENTIFIER = re.compile(rb"[A-Za-z_$][\w$]*")
_LITERAL = re.compile(rb"//[^\r\n]*|\"(?:[^\"\\]|\\.)*\"|'(?:[^'\\]|\\.)*'")
_APPEND = re.compile(rb"[A-Za-z_][A-Za-z_0-9 \t\r\n(){}<>,.:=+*&;!-]*[};]")
_RESERVED = {b"import", b"export", b"module", b"asm", b"_asm", b"_Pragma"}


def simple_append(content, witness, macros):
    """Only a new line after an unchanged, Clang-confirmed closing token."""
    end = witness.get("append_at")
    if not end or end >= len(content) or digest(content[:end]) != witness["source"]:
        return False
    if content[end - 1] != 10 and not content[end:].lstrip(b" \t").startswith((b"\n", b"\r\n")):
        return False
    # Restrict spelling, not C++ validity. In particular there are no
    # comments, quoted strings, escaped lines, preprocessing directives,
    # asm, pragmas or imports. The real compile still checks the declaration.
    tail = content[end:].strip(b" \t\r\n")
    if not _APPEND.fullmatch(tail) or b"__" in tail:
        return False
    names = set(_IDENTIFIER.findall(tail))
    # PP.macros() includes historical entries. A now-undefined macro may have
    # influenced earlier code, so subtract it only in this append-only check.
    conflicts = macros.intersection(names)
    if conflicts:
        conflicts.difference_update(s.encode() for s in witness.get("undefined_at_end", ()))
    return not conflicts and _RESERVED.isdisjoint(names)


def numeric_shape(body, slots):
    """Only mask positions confirmed by Clang as final, main-file tokens."""
    count = 0

    def replace(match):
        nonlocal count
        count += 1
        return b"\0" if count in slots else match[0]

    return _NUMBER.sub(replace, body)


def statement_shape(body, macros):
    # Only remove a complete, single-line statement with no possibility of
    # changing a macro argument. Preserve physical line counts and all lines
    # touching multiline expressions. Never try to parse C++ declarations.
    if any(t in body for t in (b"/*", b"*/", b'R"', b"\\u", b"\\U", b"\0", b"\r\r")):
        return None
    if not body.isascii():
        try:
            body.decode("utf-8")
        except UnicodeDecodeError:
            return None
    depth = 0
    lines = []
    for line in body.split(b"\n"):
        code = _LITERAL.sub(b" ", line)
        # UTF-8 comments and ordinary string literals are fine. A non-ASCII
        # identifier could be a macro which the byte-level lexer would miss.
        if not code.isascii():
            return None
        if any(x in code for x in (b'"', b"'", b"\\", b"\v", b"\f")) or b"\r" in code.rstrip(b"\r"):
            return None
        standalone = depth == 0
        for ch in re.findall(rb"[()]", code):
            depth += 1 if ch == b"(" else -1
            if depth < 0:
                return None
        if (standalone and depth == 0 and code.rstrip().endswith(b";")
                and not code.lstrip().startswith(b"(") and macros.isdisjoint(_IDENTIFIER.findall(line))):
            line = b"\0"
        lines.append(line)
    return b"\n".join(lines) if not depth else None


def digest(data):
    return hashlib.sha256(data).hexdigest() if data is not None else None


def lookup_prefix(prefix):
    """A coarse lookup hint. A hit still needs Clang evidence for every changed number."""
    if not prefix or prefix.startswith(("source:", "registration:")):
        return prefix
    raw = prefix.encode("utf-8")
    # Never coarsen a directive line, even a literal #define or #if.
    shape = b"".join(line if b"#" in line else _NUMBER.sub(b"\0", line)
                     for line in raw.splitlines(keepends=True))
    return prefix if shape == raw else {"numeric": digest(shape)}


def write_witness(path, source, prefix, proof, *, content=None):
    """Store the bounded, owned result beside the .d and -H output."""
    if content is None:
        content = source.read_bytes()
    # A one-shot fallback can still cache identical input. Its include
    # prefix alone says nothing about errors in a subsequent macro use.
    if not proof:
        path.write_text(json.dumps(dict(source=digest(content), exact=True)), encoding="utf-8")
        return
    start = len(prefix.encode("utf-8-sig" if content.startswith(b"\xef\xbb\xbf") else "utf-8"))
    body = content[start:]
    numbers = set(proof["numbers"])
    # Offsets come from Clang's final tokens. Macro arguments, inactive
    # branches, #line, filenames and quoted digits never supply a slot.
    slots = [i for i, m in enumerate(_NUMBER.finditer(content), 1) if m.start() in numbers]
    # Older workers report macros but omit identifiers disabled by a
    # pragma. They can still prove a numeric edit, never a changed name.
    complete = "forbidden" in proof
    forbidden = set(proof.get("forbidden", ()))
    names = sorted(set(proof["macros"]) | forbidden)
    statements = statement_shape(body, {name.encode() for name in names}) if complete else None
    # Older companions supply no terminator. A macro argument, an inactive
    # region and a delimiter inside a string cannot provide this offset.
    end = proof.get("terminator", 0)
    append = (complete and start < end <= len(content) and content[end - 1] in b";}"
              and not content[end:].strip(b" \t\r\n") and b"\0" not in content)
    undefined = sorted(set(proof.get("undefined_at_end", ())) - forbidden) if append else []
    result = dict(source=digest(content), start=start, prefix=digest(content[:start]), slots=slots,
                  numeric=digest(numeric_shape(content, set(slots))) if slots and b"\0" not in content else None,
                  append_at=len(content) if append else None, undefined_at_end=undefined,
                  names=names if statements is not None or append else [], statements=digest(statements))
    path.write_text(json.dumps(result, separators=(",", ":")), encoding="utf-8")


def accept_witness(paths, source):
    if "witness" not in paths:
        return False
    try:
        witness = json.loads(Path(paths["witness"]).read_bytes())
        content = source.read_bytes()
        if witness["source"] == digest(content):
            return True
        if witness.get("exact") or b"\0" in content:
            return False
        if witness["numeric"] and digest(numeric_shape(content, set(witness["slots"]))) == witness["numeric"]:
            return True
        start = witness["start"]
        if witness["prefix"] != digest(content[:start]):
            return False
        body = content[start:]
        macros = {name.encode() for name in witness["names"]}
        if simple_append(content, witness, macros):
            return True
        if witness["statements"]:
            return digest(statement_shape(body, macros)) == witness["statements"]
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return False
    return False
