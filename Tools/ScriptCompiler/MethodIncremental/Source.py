"""A deliberately small grammar for edits inside Clang-provided byte ranges."""

from dataclasses import dataclass, replace
import re


class Fallback(ValueError):
    """The caller must use a fresh full translation unit for this request."""


def require(ok, reason):
    if not ok:
        raise Fallback(reason)


@dataclass(frozen=True)
class Method:
    owner: str
    name: str
    start: int
    ident: int
    body: int
    end: int
    line: int
    kind: str

    @property
    def qualified(self):
        return self.owner + "::" + self.name

    def fragment(self, original, body, path):
        # The full edited source is kept alive beside the OBJ for CodeView.
        return (f'#line {self.line} "{path.as_posix()}"\n'.encode() +
                original[self.start:self.ident] + self.owner.encode() + b"::" +
                original[self.ident:self.body] + body + b"\n")


def read_body(buf, start):
    require(buf[start:start + 1] == b"{", "body opening changed")
    depth = 0
    i = start
    while i < len(buf):
        ch = buf[i]
        if ch in (34, 39):
            require(buf[i - 1:i] != b"R", "raw string")
            i += 1
            while i < len(buf) and buf[i] != ch:
                require(buf[i] not in (10, 13), "unterminated literal")
                i += 2 if buf[i] == 92 else 1
        elif buf.startswith(b"//", i):
            i = buf.find(b"\n", i + 2)
            require(i >= 0, "unterminated line comment")
        elif buf.startswith(b"/*", i):
            i = buf.find(b"*/", i + 2)
            require(i >= 0, "unterminated comment")
            i += 1
        elif ch == 123:
            depth += 1
        elif ch == 125:
            depth -= 1
            if depth == 0:
                body = buf[start:i + 1]
                # Reject preprocessor changes, line splicing, and state that
                # would acquire a second identity in the companion image.
                for token in (b"\0", b"#", b"\\\n", b"\\\r", b"??", b"<%", b"%>",
                              b"%:", b"[", b"__", b"_Pragma", b"source_location"):
                    require(token not in body, "unsupported lexical context")
                require(not re.search(
                    rb"\b(?:static|thread_local|extern|asm|co_await|co_return|co_yield|struct|class|"
                    rb"union|enum|constexpr|consteval|constinit|alignas|goto|friend|namespace)\b",
                    body), "local state or type identity")
                return body
        i += 1
    raise Fallback("unbalanced member body")


class Scope:
    """Never let a later declaration or macro enter the selected class's lookup context."""

    def __init__(self, source, index, log):
        self.source = source
        self.methods = {}
        last = 0
        for row in index.splitlines():
            owner, name, *numbers, kind = row.split("\t")
            method = Method(owner, name, *map(int, numbers), kind)
            require(all(re.fullmatch(r"[A-Za-z_]\w*", s, re.ASCII) for s in (owner, name)),
                    "nonordinary identifier")
            require(method.qualified not in self.methods, "ambiguous member")
            require(last <= method.start < method.ident < method.body < method.end <= len(source)
                    and source.startswith(name.encode(), method.ident)
                    and method.line == source.count(b"\n", 0, method.start) + 1, "invalid Clang range")
            require(read_body(source, method.body) == source[method.body:method.end], "body range mismatch")
            signature = source[method.start:method.body]
            require(not re.search(rb"\b(?:auto|decltype|consteval|constexpr|static|virtual|override)\b", signature)
                    and b"#" not in signature, "unsupported signature")
            last = method.end
            self.methods[method.qualified] = method
        owners = {m.owner for m in self.methods.values()}
        require(len(owners) == 1, "expected one complete class per scope")
        self.owner = owners.pop()
        bounds = [(int(a), int(b)) for name, a, b in
                  re.findall(r"^record-boundary (\w+) (\d+) (\d+)", log, re.M) if name == self.owner]
        require(len(bounds) == 1, "ambiguous class boundary")
        start, end = bounds[0]
        require(source.startswith(self.owner.encode(), start) and
                all(start < m.start < m.end <= end for m in self.methods.values()), "wrong class extent")
        self.prefix = self._prefix(start, end)
        self.locations = [(key, int(line)) for key, line in
                          re.findall(r"^source-sensitive (\S+) (\d+)", log, re.M)]
        for key, line in self.locations:
            require(key not in {"__COUNTER__", "__TIMESTAMP__", "__DATE__", "__TIME__"},
                    "volatile expansion")
            require(not any(m.line <= line <= source.count(b"\n", 0, m.end) + 1
                            for m in self.methods.values()), "source-dependent member")
        self.initial = self.split(source)

    def _prefix(self, start, end):
        tail = re.match(rb"}[ \t\r\n]*;", self.source[end:])
        require(tail, "expected simple class terminator")
        cut = end + tail.end()
        text = self.source[:cut]
        require(not any(t in text for t in (b"\\\n", b"\\\r", b"%:", b"??", b"/*", b'R"')),
                "ambiguous preprocessing context")
        require(b"#" not in text[start:], "in-class directive")
        depth = 0
        for line in text[:start].splitlines():
            if b"#" not in line:
                continue
            match = re.fullmatch(rb"[ \t]*#[ \t]*(\w+)(.*)", line)
            require(match, "ambiguous preprocessing line")
            op = match[1]
            if op in (b"if", b"ifdef", b"ifndef"):
                depth += 1
            elif op == b"endif":
                depth -= 1
            else:
                require(op in (b"include", b"define", b"undef", b"else", b"elif"), "unsupported directive")
            require(depth >= 0, "conditional underflow")
        return text + b"\n" + b"#endif\n" * depth

    def split(self, edit):
        old = new = shift = 0
        bodies = {}
        shifts = []
        for key, m in self.methods.items():
            fixed = self.source[old:m.body]
            require(edit.startswith(fixed, new), "declaration or enclosing context changed")
            new += len(fixed)
            body = read_body(edit, new)
            bodies[key] = (replace(m, line=m.line + shift), body)
            new += len(body)
            old = m.end
            before = self.source.count(b"\n", m.body, m.end)
            delta = body.count(b"\n") - before
            if delta:
                shifts.append((m.line, delta))
                shift += delta
        require(self.source[old:] == edit[new:], "outside member body")
        if shifts:
            require(not any(s in self.source for s in (b"__builtin_LINE", b"__builtin_COLUMN",
                                                        b"source_location", b"#line")), "source locations")
            for macro, line in self.locations:
                if macro == "__LINE__":
                    require(not sum(n for start, n in shifts if start <= line), "line-dependent macro moved")
        return bodies
