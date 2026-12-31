"""Secondary proof for changing a literal include in a native script header.

This is deliberately distinct from cache validity. All affected C++ and UHT
actions must finish before checking the new ABI. The primary key stays strict.
"""
import hashlib
from pathlib import Path
import re
from ScriptReload import fingerprint

INCLUDE = re.compile(rb'[ \t]*#[ \t]*include[ \t]*"([A-Za-z0-9_./-]+)"[ \t]*(?://[^\r\n]*)?')
GENERATED_LINE = re.compile(rb'(\bFID_\w+_h_)[0-9]+(?=_[A-Z])')


def digest(data):
    return hashlib.sha256(data).hexdigest()


def simple_helper(data):
    """Only independent declaration headers. No pragmas, includes or defines."""
    body = data.removeprefix(b'\xef\xbb\xbf')
    match = re.match(rb'[ \t]*#[ \t]*pragma[ \t]+once[ \t]*\r?\n', body)
    if not match or len(body) > 1024 * 1024:
        return False
    body = body[match.end():]
    if any(t in body for t in (b'??', b'\\', b'/*', b'"', b"'", b'__pragma', b'_Pragma')):
        return False
    body = re.sub(rb'//[^\r\n]*', b'', body)
    # Only namespace blocks, simple data records and function prototypes.
    # A definition, initializer, typedef, packing directive, user macro or
    # free variable must stay in the strict compilation/registration key.
    if (re.search(rb'[^ \r\n\t{}();,&*A-Za-z0-9_]', body) or
            re.search(rb'\b(?:UCLASS|USTRUCT|UENUM|GENERATED_BODY|UPROPERTY|UFUNCTION|using|typedef|template|'
                      rb'inline|static|extern|thread_local|constexpr|friend|virtual|auto|operator|asm)\b', body)):
        return False
    stack, record, begin = [], False, 0
    for token in re.finditer(rb'[{};]', body):
        prefix = body[begin:token.start()].strip()
        begin = token.end()
        if token[0] == b'{':
            if record or not re.fullmatch(rb'(?:struct|namespace)\s+[A-Za-z_]\w*', prefix):
                return False
            record = prefix.startswith(b'struct')
            stack.append(record)
        elif token[0] == b'}':
            if prefix or not stack:
                return False
            stack.pop()
            record = bool(stack and stack[-1])
        elif prefix:
            if record:
                if not re.fullmatch(rb'[A-Za-z_]\w*(?:\s+[A-Za-z_]\w*){1,3}', prefix):
                    return False
            elif not re.fullmatch(rb'[A-Za-z_]\w*\s+[A-Za-z_]\w*\s*\([\w\s,*&]*\)', prefix):
                return False
    return not stack and not body[begin:].strip()


def normalized(data, header, helpers):
    """A directive inside a branch, comment or class must remain byte-exact."""
    if any(x in data for x in (b'\\\n', b'\\\r\n', b'??/')):
        return data, []
    bom = b'\xef\xbb\xbf' if data.startswith(b'\xef\xbb\xbf') else b''
    data = data[len(bom):]
    output, removed = [bom], []
    consumed = 0
    for line in data.splitlines(keepends=True):
        consumed += len(line)
        text = line.rstrip(b'\r\n')
        match = INCLUDE.fullmatch(text)
        if match:
            name = match[1].decode('ascii')
            path = header.parent / name
            if (not Path(name).is_absolute() and '..' not in Path(name).parts and path in helpers):
                removed.append(str(path))
                continue
        elif text.strip() and not re.fullmatch(rb'[ \t]*(?://[^\r\n]*|#[ \t]*pragma[ \t]+once[ \t]*)', text):
            # Leave anything after a conditional, macro, raw string etc alone.
            return b''.join(output) + line + data[consumed:], removed
        output.append(line)
    return b''.join(output), removed


def without_locations(row):
    return dict(row, fields=[{k: v for k, v in f.items() if k not in ('begin', 'loc', 'end', 'after')}
                             for f in row['fields']])


def evidence(build, reload, headers, generated, metadata, context, inputs, modules):
    """Require complete, agreeing records for all reflected definitions."""
    if not reload or not metadata.get('classes') or reload.conflicts or not reload.records:
        return None
    wanted = []
    for key, prefixes in (('classes', 'AU'), ('structs', 'F')):
        for item in metadata.get(key, ()):
            file = str(Path(item.get('source', {}).get('path', headers[0])))
            name = item['path'].rsplit('.', 1)[-1]
            matches = [(file, c+name) for c in prefixes if (file, c+name) in reload.records]
            if len(matches) != 1:
                return None
            wanted.append(matches[0])
    if not wanted or len(set(wanted)) != len(wanted):
        return None

    frozen = inputs.copy()
    helpers = {}
    # A generated method edit can bring in the entire UHT closure. Skip
    # construction of Path and every ancestor for obvious non-script names.
    # This is only a negative filter. The strict digest still covers ALL
    # inputs, including skipped names and siblings such as ScriptsBackup.
    folder = build.script_root.name.casefold() if getattr(reload, 'stamps', None) else ''
    for name, stamp in frozen.items():
        if folder and folder not in name.casefold():
            continue
        path = Path(name)
        if (path.suffix in ('.h', '.hpp') and path not in headers and path.is_relative_to(build.script_root)
                and not name.endswith('.generated.h')):
            data = path.read_bytes()
            if digest(data) != stamp:
                raise ValueError(f"Script input changed during ABI verification: {path}")
            if simple_helper(data):
                helpers[path] = stamp
    normalized_headers, omitted = {}, set()
    for i, path in enumerate(headers):
        data = path.read_bytes()
        if digest(data) != frozen.pop(str(path), None):
            return None
        generated_file = generated['header' if not i else 'header'+str(i)]
        glue = generated_file.read_bytes()
        if digest(glue) != build.file_hash(generated_file):
            raise ValueError(f"Generated header changed during ABI verification: {generated_file}")
        if build.generated_include:
            frozen.pop(str(build.generated_include / generated_file.name), None)
        content, skipped = normalized(data, path, helpers)
        omitted.update(skipped)
        normalized_headers[str(path)] = [digest(content), digest(GENERATED_LINE.sub(rb'\1LINE', glue))]
    # Keep changed contents of a helper significant on both sides. Only an
    # added or removed dependency edge to an inert header may vary.
    variable = {name: frozen.pop(name) for name in sorted(omitted)}
    declarations = sorted((key, without_locations(value)) for key, value in reload.records.items()
                          if Path(key[0]) in headers)
    abi = fingerprint(declarations)
    stable = fingerprint(dict(version=1, context=context, headers=normalized_headers, inputs=frozen,
                              modules=sorted(modules), reflected=wanted, glue=metadata['glue_abi_sha256']))
    return dict(version=1, abi=abi, stable=stable, helpers=variable, count=len(wanted))
