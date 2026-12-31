"""Shape and registration plan for one atomic native class/struct batch.

Only Clang supplies offsets. The source scanner may narrow eligibility but
must not infer storage from spelling. Unknown native storage blocks its owner.
"""
from pathlib import Path

from PropertyReload import _end, native_call, _constructors
from ScriptLayout import digest, without_locations
from ScriptReload import fingerprint
from TypedReflectionDiscovery import _tokens


def _declaration(tokens, positions, values, field):
    start = positions[field['begin']]
    name = positions[field['loc']]
    end = positions[field['end']] + 1
    # Clang's end points to the beginning of the final token. Our small
    # tokenizer may split a number such as 17 into two tokens. Consume
    # only bytes actually covered by Clang's physical token range.
    if 'after' in field:
        if not field['end'] < field['after']:
            raise ValueError()
        while end < len(tokens) and tokens[end].offset < field['after']:
            end += 1
    if (not start <= name < end or values[name] != field['name'] or values[end] != ';'
            or 'width' in field or any(v in ('const', 'volatile', 'mutable', 'static', 'constexpr', '&')
                                       for v in values[start:name])):
        raise ValueError()
    face = start
    if start and values[start - 1] == ')':
        # Only an adjacent, fully matched UPROPERTY belongs to this field.
        for i in range(start - 2, -1, -1):
            if values[i] in (';', '{', '}'):
                break
            if values[i] == 'UPROPERTY':
                if _end(values, i+1, '(', ')') != start:
                    raise ValueError()
                face = i
                break
    if any(t.kind == "directive" for t in tokens[face:end]):
        raise ValueError()
    if start == name or end <= name or field['offset'] % 8 or field['bits'] % 8:
        raise ValueError()
    kind = field.get('storage', '')
    spelling = ''.join(values[start:name])
    if not kind and not field.get('record_file'):
        # A matching byte count or an alias in a different namespace cannot
        # prove that casting this field to an engine value type is legal.
        record = field.get('record', '').split('<', 1)[0]
        canonical = field['type'].replace('class ', '').replace('struct ', '').replace(' ', '')
        if spelling == record and record in ('FString', 'FName', 'FGuid', 'FLinearColor', 'FColor'):
            kind = spelling
        elif (spelling == 'TArray<int32>' and record == 'TArray'
              and canonical in ('TArray<int>', 'TArray<int,TSizedDefaultAllocator<32>>',
                                'TArray<int,FDefaultAllocator>')):
            kind = spelling
        elif spelling in ('FVector', 'FVector2D', 'FRotator', 'FQuat', 'FTransform'):
            expected = 'UE::Math::T'+spelling[1:]
            if expected == record and canonical == expected+'<double>':
                kind = spelling
    return face, end+1, dict(name=field['name'], offset=field['offset']//8, size=field['bits']//8,
                             reflected=face != start, kind=kind,
                             signature=fingerprint([values[face:end], field['type'], field['access']]))


def _scan(build, header, rows):
    payload = header.read_bytes()
    if digest(payload) != build.file_hash(header):
        raise ValueError()
    tokens = list(_tokens(payload.decode('utf-8')))
    values = [t.text for t in tokens]
    pos = {t.offset: i for i, t in enumerate(tokens)}
    hidden = set()
    descriptions = {}
    for row in rows:
        fields = []
        for f in row["fields"]:
            start, end, field = _declaration(tokens, pos, values, f)
            removed = set(range(start, end))
            if hidden.intersection(removed):
                raise ValueError()
            hidden.update(removed)
            fields.append(field)
        descriptions[row['name']] = fields
    # Keep bases, custom constructors, virtuals, inline implementations,
    # directives, access, UCLASS and USTRUCT options in the fixed shell.
    return fingerprint([v for i, v in enumerate(values) if i not in hidden]), descriptions


def describe(build, reload, common, headers, metadata):
    if not reload or not reload.records or reload.conflicts:
        return None
    try:
        roots, by_file = {}, {}
        for (file, name), row in reload.records.items():
            by_file.setdefault(str(Path(file)), []).append(row)
        for category, prefixes in (('classes', 'UA'), ('structs', 'F')):
            for item in metadata.get(category, ()):
                file = str(Path(item.get('source', {}).get('path', headers[0])))
                short = item['path'].rsplit('.', 1)[-1]
                choices = [(file, c+short) for c in prefixes if (file, c+short) in reload.records]
                if len(choices) != 1 or choices[0] in roots:
                    return None
                roots[choices[0]] = (item['path'], category == 'structs')
        if not roots or len(roots) > 512:
            return None
        known = set(roots)
        def walk(key, depth=0):
            if depth > 16:
                raise ValueError()
            for f in reload.records[key]['fields']:
                if f.get('record_file'):
                    child = (str(Path(f['record_file'])), f['record'])
                    if child not in known:
                        known.add(child)
                        walk(child, depth+1)
        for key in roots:
            walk(key)
        external = common['inputs'].copy()
        shapes, shells, fixed = {}, {}, {}
        for file in sorted({k[0] for k in known}):
            path = Path(file)
            if not path.is_relative_to(build.script_root) or path.suffix.lower() not in ('.h', '.hpp'):
                return None
            rows = [row for row in by_file[file] if (file, row['name']) in known]
            shell, fields = _scan(build, path, rows)
            shells[file] = shell
            if path not in headers:
                if external.pop(file, None) != build.file_hash(path):
                    return None
            for row in rows:
                key = (file, row['name'])
                shapes[key] = fields[row['name']]
                fixed[row['name']] = {k: v for k, v in row.items()
                                      if k in ('name','file','bases','methods','vfptr','vbptr','trivial_destructor')}
        for h in headers:
            shells.setdefault(str(h), build.file_hash(h))
        result = {}
        for key, (path, is_struct) in roots.items():
            row = reload.records[key]
            flat, used, seen = [], set(), set()
            def flatten(k, offset=0, prefix='', depth=0):
                if depth > 16 or len(flat) > 2048:
                    raise ValueError()
                node = reload.records[k]
                if depth and node['bases']:
                    # The addresses of untracked base subobjects are not fields.
                    raise ValueError()
                for shape, f in zip(shapes[k], node['fields'], strict=True):
                    label = prefix + shape['name']
                    if label.casefold() in seen:
                        raise ValueError()
                    seen.add(label.casefold())
                    entry = dict(shape, name=label, offset=offset+shape['offset'])
                    child = None
                    if f.get('record_file'):
                        child = (str(Path(f['record_file'])), f['record'])
                        entry['kind'] = 'record'
                        if child in roots:
                            used.add(roots[child][0])
                    # Direct reflected fields are copied by UE. Nested values
                    # also get an explicit, name-based snapshot across struct
                    # identity changes. No vptr, allocator or padding is copied.
                    if not depth and not is_struct and shape['reflected'] and not child:
                        entry['kind'] = 'property'
                    # An unrelated sibling may own arbitrary resources. Keep
                    # its exact layout, but never authorize its reinstancing.
                    if not entry['kind']:
                        entry['kind'] = 'opaque'
                    if entry['offset']+entry['size'] > row['size']:
                        raise ValueError()
                    flat.append(entry)
                    if child:
                        flatten(child, entry['offset'], label+'.', depth+1)
            flatten(key)
            result[path] = dict(struct=is_struct, size=row['size'], alignment=row['alignment'],
                                fields=flat, uses=sorted(used), layout=fingerprint(without_locations(row)))
        baseline = dict(common, inputs=external, shells=shells, records=fixed, names=sorted(result))
        return dict(version=1, base=fingerprint(baseline), types=result)
    except (KeyError, ValueError, IndexError, TypeError, UnicodeError):
        # A macro field, bitfield, inaccessible template definition or
        # ambiguous range cannot prove eligibility for this broader path.
        return None


def exports(module, package, classes, tables, enums, detached):
    """Validate all old registrations before binding or enqueueing any type."""
    plan, binds, queue, shapes = [], [], [], []
    for i, (name, parent, functions) in enumerate(classes):
        info = 'Z_Registration_Info_UClass_' + name
        check = native_call('CheckClass', name, f'C{i}, {parent}, {info}, {functions}, Keep', detached)
        size = f'UEClingBinding_{name}().Size' if detached else f'sizeof({name})'
        align = f'UEClingBinding_{name}().Alignment' if detached else f'alignof({name})'
        shapes.append(f'''    if (!IsStruct && FCString::Strcmp(Path, TEXT("/Script/{module}.{name[1:]}")) == 0)
        return SIZE_T(Size) == {size} && SIZE_T(Alignment) == {align};''')
        plan.append(f'''    UClass* C{i} = FindObject<UClass>(Package, TEXT("{name[1:]}"));
    if (!C{i} || C{i}->GetSuperClass() != {parent} || {info}.InnerSingleton || {info}.OuterSingleton) return false;
    const FClassRegistrationInfo* Old{i} = ClassOwner(C{i});
    if (Old{i}) ++Matched;
    else if (!{check}) return false;''')
        binds.append(f'    if (!Old{i}) UEClingNative::Bind({info}, C{i});')
        queue.append(f'''    if (Old{i})
    {{
        RegisterCompiledInInfo(Z_Construct_UClass_{name}, TEXT("/Script/{module}"), TEXT("{name}"), {info},
            CONSTRUCT_RELOAD_VERSION_INFO(FClassReloadVersionInfo, {size}, Old{i}->ReloadVersionInfo.Hash + 1u));
    }}''')
    select, lookups = [], []
    for table in tables:
        shapes.append(f'''    if (IsStruct)
    {{
        for (const auto& R : {table})
            if (R.Info && FString::Printf(TEXT("/Script/{module}.%s"), R.Name) == Path)
                return SIZE_T(Size) == R.VersionInfo.Size;
    }}''')
        lookups.append(f'''    for (const auto& R : {table})
        if (R.Info && FCString::Strcmp(Name, R.Name) == 0) return R.Info;''')
        select.append(f'''    for (const auto& R : {table})
    {{
        UScriptStruct* Current = FindObject<UScriptStruct>(Package, R.Name);
        if (!Current || !R.Info || R.Info->InnerSingleton || R.Info->OuterSingleton) return false;
        if (const auto* Old = StructOwner(Current))
        {{
            if (!R.CreateCppStructOps) return false;
            auto& Entry = Selected.Add_GetRef(R);
            Entry.VersionInfo.Hash = Old->ReloadVersionInfo.Hash + 1u;
        }}
        else
        {{
            Unchanged.Emplace(R.Info, Current);
        }}
    }}''')
    lines = '\n'.join
    return f'''
#if WITH_RELOAD
extern "C" __declspec(dllexport) bool UEClingCheckNativeShape(const TCHAR* Path, int32 Size, int32 Alignment, bool IsStruct)
{{
    if (!Path || Size <= 0 || Alignment <= 0) return false;
{lines(shapes)}
    return false;
}}
extern "C" __declspec(dllexport) const FStructRegistrationInfo* UEClingStructOwner(const TCHAR* Name)
{{
    if (!Name) return nullptr;
{lines(lookups)}
    return nullptr;
}}
extern "C" __declspec(dllexport) bool UEClingReplaceNativeTypes(UPackage* Package,
    const FClassRegistrationInfo* const* Classes, int32 NumClasses,
    const FStructRegistrationInfo* const* Structs, int32 NumStructs, bool Apply)
{{
    if (!IsInGameThread() || IsGarbageCollecting() || !Package || {package}.OuterSingleton
        || Package->GetName() != TEXT("/Script/{module}") || NumClasses < 0 || NumStructs < 0
        || (NumClasses && !Classes) || (NumStructs && !Structs) || !(NumClasses || NumStructs)) return false;
    [[maybe_unused]] auto ClassOwner = [=](UClass* Type) -> const FClassRegistrationInfo*
    {{
        for (int32 I = 0; I < NumClasses; ++I)
            if (Classes[I] && Classes[I]->OuterSingleton == Type) return Classes[I];
        return nullptr;
    }};
    auto StructOwner = [=](UScriptStruct* Type) -> const FStructRegistrationInfo*
    {{
        for (int32 I = 0; I < NumStructs; ++I)
            if (Structs[I] && Structs[I]->OuterSingleton == Type) return Structs[I];
        return nullptr;
    }};
    int32 Matched = 0;
    TArray<UEClingNative::FReplacement> Keep;
    TArray<FStructRegisterCompiledInInfo> Selected;
    TArray<TPair<FStructRegistrationInfo*, UScriptStruct*>> Unchanged;
{lines(plan)}
{lines(select)}
    if (Matched != NumClasses || Selected.Num() != NumStructs) return false;
    if (!Apply) return true;
    const IReload* Reload = GetActiveReloadInterface();
    if (!Reload || Reload->GetType() != EActiveReloadType::Reinstancing || !Reload->GetEnableReinstancing(false)) return false;
    {package}.OuterSingleton = Package;
{lines(binds)}
    for (auto& Pair : Unchanged) UEClingNative::Bind(*Pair.Key, Pair.Value);
{lines(enums)}
    if (NumStructs)
        RegisterCompiledInInfo(TEXT("/Script/{module}"), nullptr, 0, Selected.GetData(), Selected.Num(), nullptr, 0, nullptr, 0);
{lines(queue)}
    ProcessNewlyLoadedUObjects(FName(TEXT("{module}")));
{_constructors(classes, detached)}
    for (const auto& Update : Keep)
    {{
        Update.Entry->Pointer = Update.Pointer;
        Update.Function->SetNativeFunc(Update.Pointer);
    }}
    return true;
}}
#endif
'''
