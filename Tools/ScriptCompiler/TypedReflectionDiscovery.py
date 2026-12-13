"""Associate script reflection markers with declarations from a Clang AST dump."""

from bisect import bisect_right
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re


class DiscoveryError(ValueError):
    """A reflected declaration is malformed or outside the supported subset."""


# The bootstrap scanner recognizes markers and records source locations. It does
# not interpret C++ types, field declarations or function signatures.
_TOKEN = re.compile(
    r'(?P<directive>^[ \t]*\#(?:\\\r?\n|[^\r\n])*)'
    r'|(?P<comment>//[^\r\n]*|/\*.*?\*/)'
    r'|(?P<raw>(?:u8|[uUL])?R"(?P<delimiter>[^\s\\()]{0,16})\(.*?\)(?P=delimiter)")'
    r'|(?P<string>"(?:\\.|[^"\\\r\n])*")'
    r"|(?P<character>'(?:\\.|[^'\\\r\n])*')"
    r'|(?P<identifier>[A-Za-z_][A-Za-z_0-9]*)'
    r'|(?P<space>[^\S\r\n]+|[\r\n\ufeff])|(?P<punctuation>.)',
    re.MULTILINE | re.DOTALL,
)
_INCLUDE = re.compile(r"^\s*#\s*include\b(.*)$", re.DOTALL)
_INCLUDE_TARGET = re.compile(r'^("[^"\r\n]+"|<[^>\r\n]+>)\s*(?://[^\r\n]*|/\*.*?\*/\s*)?$')
_IDENTIFIER = re.compile(r"[A-Za-z_][A-Za-z_0-9]*")
_DECIMAL = re.compile(rb"0|[1-9][0-9]{0,9}")
_MACROS = {"UCLASS", "GENERATED_BODY", "UPROPERTY", "UFUNCTION"}
_UNSUPPORTED_MARKERS = {"GENERATED_BODY_LEGACY", "GENERATED_UCLASS_BODY", "USTRUCT", "UINTERFACE", "UENUM", "UDELEGATE"}
_FLAGS = {
    "UCLASS": {"BlueprintType", "Blueprintable"},
    "GENERATED_BODY": set(),
    "UPROPERTY": {"EditAnywhere", "BlueprintReadWrite", "BlueprintReadOnly"},
    "UFUNCTION": {"BlueprintCallable", "BlueprintPure"},
}


@dataclass(frozen=True)
class _Token:
    text: str
    kind: str
    line: int
    offset: int


def _error(path, line, message):
    return DiscoveryError(f"{path}:{line}: {message}")


def _tokens(source):
    lines = [0, *(match.end() for match in re.finditer("\n", source))]
    byte_offset = 0
    for match in _TOKEN.finditer(source):
        text = match.group()
        kind = match.lastgroup
        if kind not in {"comment", "space"}:
            yield _Token(text, kind, bisect_right(lines, match.start()), byte_offset)
        byte_offset += len(text.encode("utf-8"))


def _read_marker(path, tokens, index):
    marker = tokens[index]
    flags = []
    category = None
    cursor = index + 1
    if cursor == len(tokens) or tokens[cursor].text != "(":
        raise _error(path, marker.line, f"expected parentheses after {marker.text}")
    cursor += 1

    while cursor < len(tokens) and tokens[cursor].text != ")":
        token = tokens[cursor]
        if token.text == "Category" and marker.text != "GENERATED_BODY":
            if category is not None or cursor + 1 >= len(tokens) or tokens[cursor + 1].text != "=":
                raise _error(path, token.line, "expected one Category = \"...\" specifier")
            if cursor + 2 >= len(tokens) or tokens[cursor + 2].kind != "string":
                raise _error(path, token.line, "Category must be a simple string literal")
            try:
                category = json.loads(tokens[cursor + 2].text)
            except ValueError as error:
                raise _error(path, token.line, "Category must be a simple string literal") from error
            if not category.isprintable():
                raise _error(path, token.line, "Category must contain only printable characters")
            cursor += 3
        elif token.text in _FLAGS[marker.text] and token.text not in flags:
            flags.append(token.text)
            cursor += 1
        else:
            raise _error(path, token.line, f"unsupported or duplicate {marker.text} specifier {token.text!r}")

        if cursor < len(tokens) and tokens[cursor].text == ",":
            cursor += 1
            if cursor == len(tokens) or tokens[cursor].text == ")":
                raise _error(path, marker.line, f"unexpected trailing comma in {marker.text}")
        elif cursor == len(tokens) or tokens[cursor].text != ")":
            raise _error(path, marker.line, f"expected comma or closing parenthesis in {marker.text}")

    if cursor == len(tokens):
        raise _error(path, marker.line, f"unterminated {marker.text}")
    if "BlueprintReadWrite" in flags and "BlueprintReadOnly" in flags:
        raise _error(path, marker.line, "BlueprintReadWrite and BlueprintReadOnly cannot be combined")
    return {"line": marker.line, "flags": tuple(flags), "category": category}, cursor + 1


def _check_generated_include(path, tokens):
    includes = []
    for token in tokens:
        if token.kind == "directive" and (match := _INCLUDE.fullmatch(token.text)):
            target = match[1].strip()
            match = _INCLUDE_TARGET.fullmatch(target)
            includes.append((token.line, match[1] if match else target))

    generated_name = f'"{path.stem}.generated.h"'
    generated_lines = [line for line, target in includes if target == generated_name]
    if len(generated_lines) != 1 or includes[-1][0] != generated_lines[0]:
        raise _error(path, 1, f"expected #include {generated_name} exactly once as the final include")
    return generated_lines[0]


def scan_header(path):
    """Return marker metadata and source positions for top-level UCLASS declarations."""
    path = Path(path).resolve()
    try:
        source = path.read_bytes().decode("utf-8")
    except UnicodeDecodeError as error:
        raise _error(path, 1, "expected a UTF-8 header") from error
    all_tokens = list(_tokens(source))
    generated_line = _check_generated_include(path, all_tokens)
    tokens = [token for token in all_tokens if token.kind != "directive"]

    classes = []
    names = set()
    body_lines = set()
    index = depth = 0
    while index < len(tokens):
        token = tokens[index]
        if token.text in _UNSUPPORTED_MARKERS:
            raise _error(path, token.line, f"{token.text} is outside the typed reflection subset")
        if token.text == "UCLASS":
            if depth:
                raise _error(path, token.line, "expected a top-level reflected class declaration")
            declaration, index = _scan_class(path, tokens, index, generated_line)
            name, body_line = declaration["class_name"], declaration["body_line"]
            if name.casefold() in names:
                raise _error(path, token.line, f"duplicate reflected class name {name}")
            if body_line in body_lines:
                raise _error(path, body_line, "each GENERATED_BODY must be on its own line")
            names.add(name.casefold())
            body_lines.add(body_line)
            classes.append({**declaration, "_source": source.encode("utf-8")})
            continue
        if token.text in _MACROS:
            raise _error(path, token.line, f"{token.text} requires a directly authored class member")
        depth += (token.text == "{") - (token.text == "}")
        index += 1

    if not classes:
        raise _error(path, 1, "expected at least one UCLASS in the header")
    return classes


def header_preview(path):
    """Predict only the exec names needed by the generated include.

    The preprocessor needs this file before we know which UE modules to
    import. Never infer a signature or property layout from these tokens.
    The build checks the entire predicted file against the final AST output.
    """
    scans = scan_header(path)
    tokens = list(_tokens(scans[0]["_source"].decode("utf-8")))
    offsets = {token.offset: i for i, token in enumerate(tokens)}
    for scan in scans:
        for method in scan["functions"]:
            offset = offsets[method["_decl_offset"]]
            prefix = [token.text for token in tokens[offset:offset + 3]]
            if (len(prefix) != 3 or prefix[0] != "int32" or prefix[2] != "("
                    or not re.fullmatch(r"[A-Za-z_]\w*", prefix[1], re.ASCII)):
                return None
            method["name"] = prefix[1]
    return scans


def _scan_class(path, tokens, class_index, generated_line):
    if tokens[class_index].line <= generated_line:
        raise _error(path, tokens[class_index].line, "expected the generated include before UCLASS")

    class_marker, cursor = _read_marker(path, tokens, class_index)
    declaration = tokens[cursor:cursor + 6]
    if (len(declaration) != 6 or declaration[0].text != "class" or declaration[1].kind != "identifier"
            or declaration[2].text != ":" or declaration[3].text != "public"
            or declaration[4].kind != "identifier" or declaration[5].text != "{"):
        raise _error(path, class_marker["line"], "expected class Name : public Base with a single named base")

    body_line = None
    properties = []
    functions = []
    depth = 0
    for index in range(cursor + 5, len(tokens)):
        token = tokens[index]
        if token.text in _UNSUPPORTED_MARKERS:
            raise _error(path, token.line, f"{token.text} is outside the typed reflection subset")
        if token.text == "{":
            depth += 1
        elif token.text == "}":
            depth -= 1
            if depth == 0:
                break
        elif token.text in _MACROS:
            if token.text == "UCLASS" or depth != 1:
                raise _error(path, token.line, f"{token.text} requires a directly authored class member")
            marker, next_index = _read_marker(path, tokens, index)
            if token.text == "GENERATED_BODY":
                if body_line is not None:
                    raise _error(path, token.line, "expected one GENERATED_BODY in the reflected class")
                body_line = token.line
                continue
            if next_index == len(tokens):
                raise _error(path, token.line, f"missing declaration after {token.text}")
            marker["_marker_offset"] = token.offset
            marker["_decl_offset"] = tokens[next_index].offset
            (properties if token.text == "UPROPERTY" else functions).append(marker)

    if body_line is None or depth:
        raise _error(path, class_marker["line"], "expected a complete class with GENERATED_BODY")
    return {
        "path": path,
        "class_name": declaration[1].text,
        "class_line": declaration[1].line,
        "base_name": declaration[4].text,
        "uclass_line": class_marker["line"],
        "body_line": body_line,
        "flags": class_marker["flags"],
        "category": class_marker["category"],
        "properties": properties,
        "functions": functions,
        "_class_offset": declaration[1].offset,
    }, index + 1


def _ast_roots(stdout):
    # A filtered Clang AST dump may contain several consecutive JSON objects.
    decoder = json.JSONDecoder()
    if isinstance(stdout, bytes):
        stdout = stdout.decode("utf-8-sig")
    next_record = re.compile(r"\S")
    cursor = 0
    while (match := next_record.search(stdout, cursor)) is not None:
        root, cursor = decoder.raw_decode(stdout, match.start())
        if not isinstance(root, dict):
            raise DiscoveryError("expected JSON objects in the Clang AST dump")
        yield root


def _records(nodes):
    for node in nodes:
        if node.get("kind") == "CXXRecordDecl" and node.get("completeDefinition"):
            yield node
        yield from _records(node.get("inner", ()))


def _same_path(ast_file, path):
    return ast_file is None or os.path.normcase(str(Path(ast_file).resolve())) == os.path.normcase(str(path))


def _int32(node):
    type_info = node.get("type", {})
    return type_info.get("qualType") == "int32" and type_info.get("desugaredQualType", "int") == "int"


def _member_rows(scan, record, marker_name, expected_kind):
    path = scan["path"]
    access = "private"
    members = {}
    for node in record.get("inner", ()):
        if node.get("kind") == "AccessSpecDecl":
            access = node.get("access")
        elif not node.get("isImplicit"):
            start = node.get("range", {}).get("begin", {})
            offset = start.get("offset")
            if offset is not None:
                members.setdefault(offset, []).append((node, access))

    marked_names = set()
    for marker in scan[marker_name]:
        matches = members.get(marker["_decl_offset"], ())
        if len(matches) != 1 or matches[0][0].get("kind") != expected_kind:
            raise _error(path, marker["line"], f"marker must precede exactly one {expected_kind}")
        node, access = matches[0]
        name = node.get("name")
        if (node.get("access", access) != "public" or not name or not _IDENTIFIER.fullmatch(name)
                or node.get("isInvalidDecl") or name in marked_names):
            raise _error(path, marker["line"], "expected a unique, public, valid reflected member")
        marked_names.add(name)
        yield {"line": marker["line"], "flags": marker["flags"], "category": marker["category"], "name": name}, node, marker


def _direct_span(node, path, includer, source_size):
    locations = node.get("range", {})
    start = locations.get("begin", {})
    stop = locations.get("end", {})
    # Direct AST locations omit spelling/expansion records for ordinary tokens.
    if any("spellingLoc" in location or "expansionLoc" in location
           or not _same_path(location.get("file"), path)
           or location.get("includedFrom", {}).get("file") != includer for location in (start, stop)):
        return None
    begin = start.get("offset")
    end = stop.get("offset")
    token_length = stop.get("tokLen")
    if (not all(isinstance(value, int) for value in (begin, end, token_length))
            or not 0 <= begin <= end < source_size or not 0 < token_length <= source_size - end):
        return None
    return begin, end + token_length


def _literal_initializer(scan, field, includer):
    if not field.get("hasInClassInitializer") or len(field.get("inner", ())) != 1:
        return None
    expression, = field["inner"]
    source = scan["_source"]
    size = len(source)
    path = scan["path"]
    span = _direct_span(expression, path, includer, size)
    field_span = _direct_span(field, path, includer, size)
    if span is None or field_span is None or field_span[0] >= span[0] or field_span[1] != span[1]:
        return None

    # -2147483648 has a long long literal but evaluates to an int32 after the
    # compiler-inserted integral conversion. No other converted forms qualify.
    min_int_cast = expression.get("kind") == "ImplicitCastExpr"
    if min_int_cast:
        if (expression.get("castKind") != "IntegralCast" or expression.get("type", {}).get("qualType") != "int"
                or len(expression.get("inner", ())) != 1):
            return None
        expression, = expression["inner"]
        if _direct_span(expression, path, includer, size) != span:
            return None
    negative = expression.get("kind") == "UnaryOperator"
    if negative:
        if expression.get("opcode") != "-" or len(expression.get("inner", ())) != 1:
            return None
        literal, = expression["inner"]
    else:
        literal = expression
    if literal.get("kind") != "IntegerLiteral":
        return None
    literal_span = _direct_span(literal, path, includer, size)
    if literal_span is None or literal_span[0] < span[0] or literal_span[1] != span[1]:
        return None
    spelling = source[literal_span[0]:literal_span[1]]
    prefix = source[span[0]:literal_span[0]]
    if not _DECIMAL.fullmatch(spelling) or (negative and not re.fullmatch(rb"-[ \t]*", prefix)) or (not negative and prefix):
        return None
    magnitude = int(spelling)
    if literal.get("value") != str(magnitude):
        return None
    if min_int_cast:
        if not negative or magnitude != 2147483648:
            return None
    elif magnitude > 2147483647 or literal.get("type", {}).get("qualType") != "int":
        return None
    # Remove only the admitted sign and digits. Other source bytes, including
    # whitespace between the unary minus and digits, remain in the fingerprint.
    return (-magnitude if negative else magnitude), span, prefix[1:] + b"0"


def _properties(scan, record, normalizations, structural_fields):
    includer = record["loc"].get("includedFrom", {}).get("file")
    source = scan["_source"]
    for row, node, marker in _member_rows(scan, record, "properties", "FieldDecl"):
        if node.get("type", {}).get("qualType") == "float" and not node.get("isBitfield"):
            # Keep the initializer in the compatibility hash. The default-update
            # and additive-reload protocols currently describe int32 fields only.
            yield {**row, "type": "float", "literal_initializer": None}
            continue
        if not _int32(node) or node.get("isBitfield"):
            raise _error(scan["path"], row["line"], "expected an ordinary int32 or float instance field")
        initializer = _literal_initializer(scan, node, includer)
        value = None
        if initializer is not None:
            value, span, spelling = initializer
            normalizations.append((*span, spelling))
        field_span = _direct_span(node, scan["path"], includer, len(source))
        if field_span is not None and (initializer is not None or not node.get("hasInClassInitializer")):
            start = marker["_marker_offset"]
            end = field_span[1]
            terminator = re.match(rb"[ \t\r\n]*;", source[end:])
            if terminator:
                structural_fields.append((start, end + terminator.end(), row["name"]))
        yield {**row, "type": "int32", "literal_initializer": value}


def _functions(scan, record):
    for row, node, _ in _member_rows(scan, record, "functions", "CXXMethodDecl"):
        signature = node.get("type", {}).get("qualType", "")
        match = re.fullmatch(r"int32 \((int32)?\)( const)?", signature)
        parameters = [child for child in node.get("inner", ()) if child.get("kind") == "ParmVarDecl"]
        if (not match or len(parameters) != int(bool(match[1])) or node.get("storageClass") == "static"
                or node.get("virtual") or node.get("pure") or node.get("explicitlyDeleted")
                or any(child.get("kind") in {"OverrideAttr", "FinalAttr"} for child in node.get("inner", ()))
                or any(not _int32(param) or not _IDENTIFIER.fullmatch(param.get("name", ""))
                       or param.get("name") == "ReturnValue" or "init" in param for param in parameters)):
            raise _error(scan["path"], row["line"], "expected a non-static, non-virtual int32 method with zero or one named int32 parameter")
        yield {
            **row, "return_type": "int32", "is_const": bool(match[2]),
            "parameters": [{"name": param["name"], "type": "int32"} for param in parameters],
        }


def _additive_schema(source, record, properties, structural_fields):
    # Reinstancing copies reflected state. A native field outside the schema can
    # hold state that would be lost when an existing object is recreated.
    fields = [node for node in record.get("inner", ()) if node.get("kind") == "FieldDecl"]
    if len(fields) != len(properties) or len(properties) != len(structural_fields):
        return "", []

    ordered = []
    base = hashlib.sha256()
    cursor = 0
    for start, stop, name in sorted(structural_fields):
        ordered.append({"name": name, "declaration_sha256": hashlib.sha256(source[start:stop]).hexdigest()})
        line_start = source.rfind(b"\n", 0, start) + 1
        line_end = source.find(b"\n", stop)
        if (line_end >= 0 and not source[line_start:start].strip(b" \t")
                and not source[stop:line_end].strip(b" \t\r")):
            while line_start > cursor:
                previous = source.rfind(b"\n", cursor, line_start - 1) + 1
                previous = max(cursor, previous)
                if source[previous:line_start].strip(b" \t\r\n"):
                    break
                line_start = previous
            start, stop = line_start, line_end + 1
        if start < cursor:
            return "", []
        base.update(source[cursor:start])
        cursor = stop
    base.update(source[cursor:])
    return base.hexdigest(), ordered


def read_ast(scan, stdout):
    """Validate the marked type and members against Clang's JSON AST dump."""
    path = scan["path"]
    try:
        definitions = [
            node for node in _records(_ast_roots(stdout))
            if node.get("name") == scan["class_name"]
            and (loc := node.get("loc", {})).get("offset") == scan["_class_offset"]
            and _same_path(loc.get("file"), path)
        ]
    except (json.JSONDecodeError, UnicodeDecodeError) as error:
        raise _error(path, scan["uclass_line"], f"invalid Clang JSON AST dump: {error}") from error
    if len(definitions) != 1:
        raise _error(path, scan["uclass_line"], f"Clang must report one complete definition of {scan['class_name']}")

    record = definitions[0]
    if record.get("definitionData", {}).get("isAbstract"):
        raise _error(path, scan["uclass_line"], "abstract C++ classes are outside the typed reflection subset")
    bases = record.get("bases", ())
    if (len(bases) != 1 or bases[0].get("access") != "public" or bases[0].get("isVirtual")
            or (base_type := bases[0].get("type", {})).get("qualType") != scan["base_name"]
            or base_type.get("desugaredQualType", scan["base_name"]) != scan["base_name"]):
        raise _error(path, scan["uclass_line"], "the Clang record must have the declared single public, non-virtual base")

    normalizations = []
    structural_fields = []
    properties = list(_properties(scan, record, normalizations, structural_fields))
    source = scan["_source"]
    cursor = 0
    normalized = hashlib.sha256()
    for start, stop, replacement in sorted(normalizations):
        if start < cursor:
            raise _error(path, scan["uclass_line"], "overlapping Clang initializer locations")
        normalized.update(source[cursor:start])
        normalized.update(replacement)
        cursor = stop
    normalized.update(source[cursor:])
    additive_header, additive_fields = _additive_schema(source, record, properties, structural_fields)

    return {
        **{key: value for key, value in scan.items() if not key.startswith("_")},
        "properties": properties,
        "functions": list(_functions(scan, record)),
        "compatibility_header_sha256": normalized.hexdigest(),
        "additive_base_header_sha256": additive_header,
        "fields": additive_fields,
    }
