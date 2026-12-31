"""Describe property-only changes after UHT or Clang has validated the class."""
import hashlib
import json
import re

from TypedReflectionDiscovery import _tokens


def _package_storage(module):
    """The buffers belong to this DLL, including inline StaticPackage() in user TUs."""
    return f'''
#ifndef UECLING_SCRIPT_PACKAGE_{module}
#define UECLING_SCRIPT_PACKAGE_{module}
namespace UEClingPackage_{module}
{{
    inline TCHAR Wide[256] = TEXT("/Script/{module}");
    inline ANSICHAR Ansi[256] = "/Script/{module}";
}}
#endif
'''


def package_header(text, module):
    # Change only the generated class macro, never authored includes or metadata.
    pattern = r'(?m)^[ \t]*DECLARE_CLASS2?\([^\n]+'
    if not re.search(pattern, text):
        return text
    def rewrite(match):
        if match[0].count(f'TEXT("/Script/{module}")') != 1:
            raise ValueError("Unsupported script class package declaration")
        return match[0].replace(f'TEXT("/Script/{module}")', f'UEClingPackage_{module}::Wide')
    return ('#include "CoreTypes.h"\n' + _package_storage(module)
            + re.sub(pattern, rewrite, text))


def _registrars(text, module):
    literal = re.escape(f'"/Script/{module}"')
    registrar = r'\bFRegisterCompiledInInfo\s+Z_CompiledInDefer(?:File|Package)_\w+'
    text, count = re.subn('(' + registrar + r'\s*[({]\s*(?:Z_Construct_UPackage__Script_\w+\s*,\s*)?)'
                          + r'TEXT\(' + literal + r'\)', lambda m: m[1] + f'UEClingPackage_{module}::Wide', text)
    if count != len(re.findall(registrar, text)):
        raise ValueError("Unsupported UHT registration package name")
    return text


def package_part(text, module):
    return '#include "CoreTypes.h"\n' + _package_storage(module) + _registrars(text, module)


def package_source(text, module, package_info):
    """Choose a session package before the first registrar runs, never after.

    The editor may retain the live ABI and request a separate reflection graph
    from this same build. Ordinary installs keep the normal /Script path.
    """
    scope = f'UEClingPackage_{module}'
    # The FPackageParams ANSI name, wide registrars and the module passed to
    # ProcessNewlyLoadedUObjects must agree. Do not rewrite user string literals.
    literal = re.escape(f'"/Script/{module}"')
    text, count = re.subn(r'(\bFPackageParams\s+\w+\s*=\s*\{\s*)' + literal + r'(?=\s*,)',
                          lambda m: m[1] + scope + '::Ansi', text)
    if count != 1:
        raise ValueError("Unsupported script FPackageParams name")
    text = _registrars(text, module)
    text = text.replace(f'FindPackage(nullptr, TEXT("/Script/{module}"))',
                        f'FindPackage(nullptr, {scope}::Wide)')
    if f'FindPackage(nullptr, {scope}::Wide)' not in text or f'ProcessNewlyLoadedUObjects(FName(TEXT("{module}")))' not in text:
        raise ValueError("Missing script installation guard or registry finalizer")
    text = text.replace(f'ProcessNewlyLoadedUObjects(FName(TEXT("{module}")))',
                        f'ProcessNewlyLoadedUObjects(FName({scope}::Wide + 8))')
    return '#include "CoreTypes.h"\n' + _package_storage(module) + text + f'''
#if WITH_EDITOR
extern "C" __declspec(dllexport) bool UEClingSelectSessionPackage(const TCHAR* Path)
{{
    static bool bSelected = false;
    if (bSelected || !IsInGameThread() || IsGarbageCollecting() || !Path ||
        {package_info}.OuterSingleton || FCString::Strncmp(Path, TEXT("/Script/UEClingSession_"), 23) != 0)
        return false;
    const int32 Length = FCString::Strlen(Path);
    if (Length != 23 + 32 || Length >= UE_ARRAY_COUNT({scope}::Wide)) return false;
    for (int32 I = 23; I < Length; ++I)
    {{
        const TCHAR Ch = Path[I];
        if (!((Ch >= '0' && Ch <= '9') || (Ch >= 'a' && Ch <= 'f'))) return false;
    }}
    if (FindPackage(nullptr, Path)) return false;
    for (int32 I = 0; I <= Length; ++I)
    {{
        {scope}::Wide[I] = Path[I];
        {scope}::Ansi[I] = static_cast<ANSICHAR>(Path[I]);
    }}
    bSelected = true;
    return true;
}}
#endif
'''


def _hash(value):
    return hashlib.sha256(json.dumps(value, ensure_ascii=False, separators=(',', ':')).encode()).hexdigest()


def _end(items, start, opening, closing):
    if items[start] != opening:
        raise ValueError()
    level = 1
    for i in range(start + 1, len(items)):
        if items[i] == opening:
            level += 1
        elif items[i] == closing:
            level -= 1
        if not level:
            return i + 1
    raise ValueError()


def _identifier(text):
    return bool(re.fullmatch(r'[A-Za-z_]\w*', text, re.ASCII))


def _field(items, i):
    declaration = _end(items, i + 1, '(', ')')
    end = items.index(';', declaration)
    value = items[declaration:end]
    split = next((j for j, s in enumerate(value) if s in ('=', '{')), len(value))
    if split < 2 or not _identifier(value[split - 1]):
        raise ValueError()
    name = value[split - 1]
    types = value[:split - 1]
    # Keep a single declarator. Bit fields, fixed arrays, multiple declarators
    # and untracked storage require a migration policy of their own.
    depth = 0
    for pos, token in enumerate(types):
        if token == '<':
            depth += 1
        elif token == '>':
            depth -= 1
        elif token == ',' and depth:
            pass
        elif token == ':' and (types[pos:pos+2] == [':', ':'] or (pos and types[pos-1] == ':')):
            pass
        elif token in ('static', 'mutable', 'constexpr', 'thread_local') or (
                token != '*' and not _identifier(token)):
            raise ValueError()
        if depth < 0:
            raise ValueError()
    if depth:
        raise ValueError()
    pos = split
    while pos < len(value):
        token = value[pos]
        if token in ('{', '('):
            pos = _end(value, pos, token, '}' if token == '{' else ')')
        elif token in (',', '}', ')'):
            raise ValueError()
        else:
            pos += 1
    return end + 1, dict(name=name, cpp_type=' '.join(types), declaration_sha256=_hash(items[i:end + 1]))


def _method(items, pos, class_name):
    # Only simple function declarations/bodies. Fail closed for a native
    # data member, function-pointer field, unknown macro or custom constructor.
    end = items.index('(', pos)
    if end - pos < 2 or any(t in (';', '{', '}', '=', '[', ']', 'UPROPERTY') for t in items[pos:end]):
        raise ValueError()
    if not _identifier(items[end - 1]) or items[end - 1] == class_name:
        raise ValueError()
    i = _end(items, end, '(', ')')
    while items[i] in ('const', 'override', 'final', 'noexcept'):
        i += 1
    if items[i] == ';':
        return i + 1
    return _end(items, i, '{', '}')


def _default_proof(text, tokens, fields, ranges):
    """Keep every byte except the digits of independent int32 initializers.

    In particular, a second initializer could read the changed member. Do
    not update one value in isolation when that expression would need to run.
    """
    if re.search(r'\\[ \t]*[\r\n]|\?\?|%:|##|\x00|R"', text):
        return None
    data = text.encode("utf-8")
    pieces, literals, cursor = [], [], 0
    for field, (start, end) in zip(fields, ranges):
        if not any(t.text in ("=", "{") for t in tokens[start:end]):
            continue
        if field["cpp_type"] != "int32":
            return None
        offset = tokens[start].offset
        match = re.fullmatch(rb'int32\s+' + field["name"].encode("ascii")
                             + rb'\s*=\s*(-?(?:0|[1-9][0-9]{0,9}))\s*', data[offset:tokens[end].offset])
        if not match or not -(2**31) <= int(match[1]) < 2**31:
            return None
        pieces.append(data[cursor:offset + match.start(1)])
        cursor = offset + match.end(1)
        literals.append((field, int(match[1])))
    if not literals:
        return None
    for field, value in literals:
        field["literal"] = value
    pieces.append(data[cursor:])
    return hashlib.sha256(b"\0".join(pieces)).hexdigest()


def _callable_signature(items, first, end, record):
    """Only new non-virtual native UFUNCTIONs. No new slots or event dispatch."""
    start = _end(items, first + 1, '(', ')')
    specifiers = set(items[first + 2:start - 1])
    if not specifiers.intersection(('BlueprintCallable', 'BlueprintPure')) or specifiers.intersection((
            'BlueprintImplementableEvent', 'BlueprintNativeEvent', 'CustomThunk', 'NetMulticast',
            'Server', 'Client', 'Exec', 'WithValidation', 'SealedEvent')):
        return None
    pos = items.index('(', start, end)
    name = items[pos - 1]
    found = [m for m in record['methods'] if m['name'] == name]
    if len(found) != 1 or any(found[0][key] for key in ('virtual', 'static', 'pure', 'overrides')):
        return None
    # Include the exact declaration and the effective type and access from Clang.
    return name, _hash([items[first:end], found[0]])


def describe(text, class_path, *, defaults=False, method_record=None):
    """Fingerprint the unchanged shell, including any sibling USTRUCT / UENUM."""
    try:
        tokens = list(_tokens(text))
        items = [x.text for x in tokens]
        if items.count('UCLASS') != 1:
            return None
        marker = _end(items, items.index('UCLASS') + 1, '(', ')')
        if items[marker] != 'class':
            return None
        start = items.index('{', marker)
        base = items.index(':', marker, start)
        name = items[base - 1] if items[base - 1] != 'final' else items[base - 2]
        if (name[0] not in 'AU' or name[1:] != class_path.split('.')[-1]
                or items[base + 1] != 'public' or start != base + 3):
            return None
        end = _end(items, start, '{', '}') - 1
        if any(t.kind == 'directive' for t in tokens[start:end]):
            return None
        i = start + 1
        fields, shell, ranges = [], items[:i], []
        fixed, methods = list(shell), {}
        while i < end:
            if items[i] == 'UPROPERTY':
                start_field = _end(items, i + 1, '(', ')')
                i, field = _field(items, i)
                ranges.append((start_field, i - 1))
                fields.append(field)
                continue
            first = i
            if items[i] in ('public', 'private', 'protected') and items[i+1] == ':':
                i += 2
            elif items[i] == ';':
                i += 1
            elif items[i] in ('GENERATED_BODY', 'UFUNCTION'):
                i = _end(items, i + 1, '(', ')')
                if items[first] == 'UFUNCTION' and method_record:
                    i = _method(items, i, name)
                    entry = _callable_signature(items, first, i, method_record)
                    if entry:
                        method, signature = entry
                        if method in methods:
                            return None
                        methods[method] = signature
                        shell.extend(items[first:i])
                        continue
            else:
                i = _method(items, i, name)
            shell.extend(items[first:i])
            fixed.extend(items[first:i])
        if i != end or len({x['name'].casefold() for x in fields}) != len(fields):
            return None
        shell.extend(items[end:])
        result = dict(shell=_hash(shell), fields=fields)
        if method_record:
            # Keep existing virtuals, constructors and generated overrides in
            # the proof. UHT adds a static exec wrapper per reflected method.
            fixed.extend(items[end:])
            abi = {k: method_record[k] for k in ('bases', 'vfptr', 'vbptr', 'trivial_destructor')}
            abi['virtuals'] = [m for m in method_record['methods'] if m['virtual']]
            result.update(method_shell=_hash([fixed, abi]), methods=methods)
        if defaults:
            proof = _default_proof(text, tokens, fields, ranges)
            if proof:
                result["default_shell"] = proof
        return result
    except (IndexError, ValueError):
        return None


def describe_schema(text, package):
    """An explicit, column-only schema must not own any persistent C++ instances.

    Keep *all* class declarations and other types in this fingerprint. Only
    the fields of one opted-in USTRUCT are examined by the separate host gate.
    """
    if 'UEClingSchemaOnly' not in text:
        return None
    try:
        tokens = list(_tokens(text))
        items = [x.text for x in tokens]
        if items.count('UEClingSchemaOnly') != 1:
            return None
        pos = items.index('UEClingSchemaOnly')
        begin = max(i for i in range(pos) if items[i] == 'USTRUCT')
        marker = _end(items, begin + 1, '(', ')')
        if (pos >= marker or 'meta' not in items[begin:pos] or items[marker] != 'struct'
                or (items[pos+1] == '=' and items[pos+2].strip('"').casefold() != 'true')):
            return None
        name = items[marker + 1]
        if not _identifier(name) or not name.startswith('F') or len(name) < 2:
            return None
        start = marker + 2
        if items[start:start+2] == [':', 'public'] and _identifier(items[start + 2]):
            start += 3
        end = _end(items, start, '{', '}') - 1
        if items[start + 1] != 'GENERATED_BODY' or any(t.kind == 'directive' for t in tokens[start:end]):
            return None
        i = _end(items, start + 2, '(', ')')
        shell, fields = items[:i], []
        while i < end:
            if items[i] != 'UPROPERTY':
                return None
            i, field = _field(items, i)
            fields.append(field)
        if i != end or not fields or len({f['name'].casefold() for f in fields}) != len(fields):
            return None
        return dict(shell=_hash(shell + items[end:]), fields=fields, path=package + '.' + name[1:])
    except (IndexError, ValueError):
        return None


def native_call(operation, name, args, detached):
    if detached:
        return f'UEClingNative::{operation}(UEClingBinding_{name}(), {args})'
    return f'UEClingNative::{operation}<{name}>({args})'


def _constructors(classes, detached):
    return '\n'.join('    ' + native_call('AdoptConstructor', name, 'Z_Registration_Info_UClass_' + name, detached) + ';'
                     for name, _, _ in classes)


def exports(name, module, *, native=False, type_checks='', type_bindings='', classes=(), detached=False):
    """Enqueue one class. Siblings keep their class, package, structs and enums."""
    package = 'Z_Registration_Info_UPackage__Script_' + module if native else 'PackageRegistration'
    super_class = f'{name}::Super::StaticClass()' if native else 'ResolveTypedScriptSuper()'
    entries = classes or [(name, super_class, '')]
    owners, checks, bindings, registration, constructors = [], [], [], [], []
    multi = len(entries) > 1
    for i, (current, parent, functions) in enumerate(entries):
        info = 'Z_Registration_Info_UClass_' + current if native else 'ClassRegistration'
        size = f'UEClingBinding_{current}().Size' if detached else f'sizeof({current})'
        owners.append(f'    if (FCString::Strcmp(Path, TEXT("/Script/{module}.{current[1:]}")) == 0) return &{info};')
        if native:
            binding = f'UEClingBinding_{current}()' if detached else f'UEClingNative::BindingFor<{current}>()'
            constructors.append(f'    if (FCString::Strcmp(Path, TEXT("/Script/{module}.{current[1:]}")) == 0) '
                                f'return {binding}.Constructor;')
        registration.append(f'''    if (Edit.Next == &{info})
    {{
        RegisterCompiledInInfo(Z_Construct_UClass_{current}, TEXT("/Script/{module}"), TEXT("{current}"), {info},
            CONSTRUCT_RELOAD_VERSION_INFO(FClassReloadVersionInfo, {size}, NextVersion));
    }}''')
        if multi:
            check = native_call('CheckClass', current, f'C{i}, {parent}, {info}, {functions}, Siblings', detached)
            checks.append(f'''        UClass* C{i} = FindObject<UClass>(Package, TEXT("{current[1:]}"));
        if (Next == &{info})
        {{
            if (C{i} != Existing || Existing->GetSuperClass() != {parent}) return false;
        }}
        else if (!{check}) return false;''')
            bindings.append(f'            if (C{i} != Existing) UEClingNative::Bind({info}, C{i});')
        else:
            checks.append(f'        if (Existing->GetSuperClass() != {parent}) return false;')
    sibling_plan = 'TArray<UEClingNative::FReplacement> Siblings;' if multi else ''
    sibling_update = '''
    // Only unchanged classes are in this plan. Their native functions may
    // call the edited class and must use the current compiled field offsets.
    for (const auto& Update : Edit.Siblings)
    {
        Update.Entry->Pointer = Update.Pointer;
        Update.Function->SetNativeFunc(Update.Pointer);
    }''' if multi else ''
    enable, disable = ('', '') if native else ('bAllowClassConstruction = true;', 'bAllowClassConstruction = false;')
    lines = '\n'.join
    constructor_export = f'''
extern "C" __declspec(dllexport) UClass::ClassConstructorType UEClingDefaultConstructorForClass(const TCHAR* Path)
{{
    if (!Path) return nullptr;
{lines(constructors)}
    return nullptr;
}}
''' if native else ''
    return f'''
#if WITH_RELOAD
{constructor_export}
static FClassRegistrationInfo* UEClingPropertyRegistration(const TCHAR* Path)
{{
    if (!Path) return nullptr;
{lines(owners)}
    return nullptr;
}}

extern "C" __declspec(dllexport) const FClassRegistrationInfo* UEClingPropertyOwnerForClass(const TCHAR* Path)
{{
    return UEClingPropertyRegistration(Path);
}}

struct FUEClingPropertyEdit
{{
    FClassRegistrationInfo* Next = nullptr;
    {sibling_plan}

    bool Prepare(UClass* Existing, bool bBind)
    {{
        if (!IsInGameThread() || IsGarbageCollecting() || !Existing || {package}.OuterSingleton
            || !Existing->HasAllClassFlags(CLASS_Native | CLASS_Constructed)
            || Existing->HasAnyClassFlags(CLASS_NewerVersionExists | CLASS_CompiledFromBlueprint))
        {{
            return false;
        }}
        Next = UEClingPropertyRegistration(*Existing->GetPathName());
        if (!Next || Next->InnerSingleton || Next->OuterSingleton) return false;
        UPackage* Package = Existing->GetOutermost();
{lines(checks)}
{type_checks}
        if (bBind)
        {{
            {package}.OuterSingleton = Package;
{lines(bindings)}
{type_bindings}
        }}
        return true;
    }}
}};

extern "C" __declspec(dllexport) bool UEClingCanReplaceProperties(UClass* Existing)
{{
    FUEClingPropertyEdit Edit;
    return Edit.Prepare(Existing, false);
}}

extern "C" __declspec(dllexport) UClass* UEClingReplaceProperties(
    UClass* Existing, const FClassRegistrationInfo* Previous)
{{
    const IReload* Reload = GetActiveReloadInterface();
    FUEClingPropertyEdit Edit;
    if (!Previous || Previous->OuterSingleton != Existing
        || !Reload || Reload->GetType() != EActiveReloadType::Reinstancing || !Edit.Prepare(Existing, true))
    {{
        return nullptr;
    }}
    // UHT can emit the same class hash for two different initializers.
    // The active class registrar owns the version even after body-only edits.
    const uint32 NextVersion = Previous->ReloadVersionInfo.Hash + 1u;
    {enable}
{lines(registration)}
    ProcessNewlyLoadedUObjects(FName(TEXT("{module}")));
    {disable}
    if (!Edit.Next->OuterSingleton || Edit.Next->OuterSingleton == Existing) return nullptr;
{_constructors(entries, detached) if multi else ''}{sibling_update}
    return Edit.Next->OuterSingleton;
}}
#endif
'''


def schema_exports(module, package, checks, bindings, tables, classes, *, detached=False):
    """Bind all class/function records, but enqueue only the selected struct."""
    lines = '\n'.join
    select = [f'''    for (const auto& R : {table})
    {{
        if (FindObject<UScriptStruct>(Package, R.Name) == Previous)
        {{
            if (Selected || !R.Info || R.Info->InnerSingleton || R.Info->OuterSingleton
                || !R.CreateCppStructOps || R.VersionInfo.Size <= SIZE_T(Previous->GetStructureSize())) return false;
            Selected = &R;
        }}
    }}''' for table in tables]
    return f'''
#if WITH_RELOAD
static bool UEClingPrepareSchema(UClass* Existing, UScriptStruct* Previous,
    TArray<UEClingNative::FReplacement>& Plan, const FStructRegisterCompiledInInfo*& Selected, bool bBind)
{{
    if (!Existing || !Previous || !IsInGameThread() || IsGarbageCollecting() || {package}.OuterSingleton)
        return false;
    UPackage* Package = Existing->GetOutermost();
    if (Package != Previous->GetOutermost() || Package->GetName() != TEXT("/Script/{module}")) return false;
{lines(checks)}
{lines(select)}
    if (!Selected) return false;
    if (bBind)
    {{
        {package}.OuterSingleton = Package;
{lines(bindings)}
    }}
    return true;
}}

extern "C" __declspec(dllexport) bool UEClingCanExtendSchema(UClass* Existing, UScriptStruct* Previous)
{{
    TArray<UEClingNative::FReplacement> Plan;
    const FStructRegisterCompiledInInfo* Selected = nullptr;
    return UEClingPrepareSchema(Existing, Previous, Plan, Selected, false);
}}

extern "C" __declspec(dllexport) UScriptStruct* UEClingExtendSchema(UClass* Existing, UScriptStruct* Previous)
{{
    IReload* Reload = GetActiveReloadInterface();
    TArray<UEClingNative::FReplacement> Plan;
    const FStructRegisterCompiledInInfo* Selected = nullptr;
    if (!Reload || Reload->GetType() != EActiveReloadType::Reinstancing || !Reload->GetEnableReinstancing(false)
        || !UEClingPrepareSchema(Existing, Previous, Plan, Selected, true)) return nullptr;
    // Use the aggregate overload: it also installs the new C++ struct ops.
    RegisterCompiledInInfo(TEXT("/Script/{module}"), nullptr, 0, Selected, 1, nullptr, 0, nullptr, 0);
    ProcessNewlyLoadedUObjects(FName(TEXT("{module}")));
    UScriptStruct* Next = Selected->Info->OuterSingleton;
    if (!Next || Next == Previous || SIZE_T(Next->GetStructureSize()) != Selected->VersionInfo.Size) return nullptr;
{_constructors(classes, detached)}
    for (const auto& Update : Plan)
    {{
        Update.Entry->Pointer = Update.Pointer;
        Update.Function->SetNativeFunc(Update.Pointer);
    }}
    return Next;
}}
#endif
'''
