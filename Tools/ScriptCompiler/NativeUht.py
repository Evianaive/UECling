"""Use this Editor target's UnrealHeaderTool for native UE reflection signatures.

Only the temporary script module can write generated code. The live target
manifest and installed engine outputs are inputs, never UHT output directories.
"""
from contextlib import ExitStack, contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
from functools import lru_cache

from TypedReflectionDiscovery import DiscoveryError, _tokens, scan_header
import PropertyReload
import NativeMigration


def use_uht(header, mode="auto"):
    if mode not in ("auto", "uht", "typed"):
        raise ValueError("Expected reflection mode auto, uht or typed")
    if mode != "auto":
        return mode == "uht"
    # Retain the typed generator's live integer default and additive layout
    # protocols only for its original declaration subset. UHT owns everything
    # else, including validation and diagnostics.
    try:
        scans = scan_header(header)
    except DiscoveryError:
        return True
    text = scans[0]["_source"].decode("utf-8")
    tokens = list(_tokens(text))
    positions = {t.offset: i for i, t in enumerate(tokens)}
    if any(t.kind == "identifier" and t.text.startswith("DECLARE_DYNAMIC_") for t in tokens):
        return True
    for scan in scans:
        # Let UHT choose constructor, inherited flags and native glue for
        # actors, components and other nontrivial inheritance hierarchies.
        if scan["base_name"] != "UObject":
            return True
        for prop in scan["properties"]:
            i = positions[prop["_decl_offset"]]
            if (tokens[i].text not in ("int32", "float") or i + 2 >= len(tokens)
                    or tokens[i+1].kind != "identifier" or tokens[i+2].text not in (";", "=")):
                return True
        for func in scan["functions"]:
            i = positions[func["_decl_offset"]]
            decl = " ".join(t.text for t in tokens[i:i+9])
            if not re.match(r"int32 \w+ \( (?:int32 \w+ )?\) (?:const )?[;{]", decl, re.ASCII):
                return True
    return False


def validate_header_names(headers, modules=()):
    """UHT looks up a file by its name across the entire target, even if we later select fewer modules."""
    owners = {}
    for path in headers:
        if path.suffix.lower() != ".h" or path.name.lower().endswith(".generated.h"):
            raise ValueError(f"Each reflected header must have its own unique .h name: {path}")
        name = path.name.casefold()
        if name in owners:
            raise ValueError(f"Reflected header names must be unique across Scripts: {owners[name]} and {path}")
        owners[name] = path
    for entry in modules:
        for key in ("ClassesHeaders", "PublicHeaders", "InternalHeaders", "PrivateHeaders"):
            for native in entry.get(key, ()):
                name = str(native).replace("\\", "/").rsplit("/", 1)[-1].casefold()
                if name in owners:
                    raise ValueError(f"Reflected header names must be unique across the target: {owners[name]} and {native}")


def make_manifest(original, module, header, destination, additional=()):
    if not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", module):
        raise ValueError("Invalid script module name")
    if any(m["Name"].casefold() == module.casefold() for m in original["Modules"]):
        raise ValueError(f"Script package {module} collides with a native module")
    # Do not load exporters from the host target. In particular, running our
    # module export again here would rewrite a live compilation input.
    modules = [dict(m, SaveExportedHeaders=False) for m in original["Modules"]]
    template = next((m for m in modules if m["Name"] == "ClingRuntime"), None)
    if template is None:
        raise ValueError("Rebuild the Editor target with UECling enabled before running UHT")
    out = destination / "uht"
    headers = [header, *additional]
    validate_header_names(headers, original["Modules"])
    root = os.path.commonpath([str(p.parent) for p in headers])
    modules.append(dict(template, Name=module, BaseDirectory=root,
        ModuleType="GameRuntime", IncludePaths=[root], OutputDirectory=str(out),
        GeneratedCPPFilenameBase=str(out / (module + ".gen")), SaveExportedHeaders=True,
        PublicHeaders=[str(p) for p in headers], ClassesHeaders=[], InternalHeaders=[], PrivateHeaders=[],
        PublicDefines=[], ModuleDependencies=["Core", "CoreUObject", "Engine"]))
    return dict(original, Modules=modules, UhtPlugins=[], ExternalDependenciesFile=str(destination/"script.deps"),
                TargetSettings=dict(original["TargetSettings"], EnableInputCacheRead=False, EnableInputCacheWrite=False))


def _defer(code, kind, suffix=""):
    # Leave the exact UHT initializers in their original preprocessor scope.
    # Unknown generated formats must not leave a registrar at DLL load time.
    pattern = r"(?ms)^[ \t]*static FRegisterCompiledInInfo\s+Z_CompiledInDefer" + kind + r"_\w+\s*[{(].*?[})];"
    matches = list(re.finditer(pattern, code))
    if len(matches) != 1 or code.count("FRegisterCompiledInInfo") != 1:
        raise ValueError(f"Unsupported UHT {kind} registration format")
    m = matches[0]
    return code[:m.start()] + f"static void UEClingRegister{kind}{suffix}()\n{{\n" + m[0] + "\n}\n" + code[m.end():]


def split_package_version(text, module):
    """Detach exactly the two matching UE 5.9 Params version fields, never metadata."""
    params = list(re.finditer(
        r"(?m)^[ \t]*static const UECodeGen_Private::FPackageParams PackageParams = \{\n"
        r"(?:[^\n]*\n){3}[ \t]*PKG_CompiledIn \| 0x[\da-fA-F]{8},\n"
        r"[ \t]*(0x[\da-fA-F]{8}),\n[ \t]*(0x[\da-fA-F]{8}),\n", text))
    registrars = list(re.finditer(
        r"(?m)^[ \t]*static FRegisterCompiledInInfo Z_CompiledInDeferPackage_\w+\([^\n]+"
        r"CONSTRUCT_RELOAD_VERSION_INFO\(FPackageReloadVersionInfo, "
        r"(0x[\da-fA-F]{8}), (0x[\da-fA-F]{8})\)\);[ \t]*$", text))
    if (len(params) != 1 or len(registrars) != 1 or params[0].groups() != registrars[0].groups()
            or params[0].end() > registrars[0].start()):
        return text, None
    # The values remain those of the original UHT. Both uses are inside
    # deferred functions. Linking a new object updates both without an init
    # callback, a mutable global, or changing the previously loaded DLL.
    name = "UEClingPackageVersion_" + module
    for m in (registrars[0], params[0]):
        for pos in (2, 1):
            text = text[:m.start(pos)] + name + f"[{pos-1}]" + text[m.end(pos):]
    declaration = f"extern const unsigned int {name}[2]"
    data = declaration + " = {" + ", ".join(params[0].groups()) + "};\n"
    return declaration + ";\n" + text, data


def _native_function_view(table):
    # UHT emits a real, fixed-size array. Keep its element type and length,
    # bypassing UE's generic range/concept instantiations in each private TU.
    return f"MakeConstArrayView({table}, UE_ARRAY_COUNT({table}))"


def _native_function_views(cpp):
    # Only adapt UE 5.9's exact native registration line inside a known
    # class block. Leave stock UHT output, metadata and unknown forms alone.
    def adapt(match):
        block = match[0]
        if not re.search(r"(?m)^[ \t]*static constexpr UE::CodeGen::FClassNativeFunction Funcs\[\] = \{", block):
            return block
        return re.sub(
            r"(?m)^([ \t]*FNativeFunctionRegistrar::RegisterFunctions\(Class,[ \t]*)"
            r"MakeConstArrayView\(UHT_STATICS::Funcs\)(\);[ \t]*)$",
            lambda m: m[1] + _native_function_view("UHT_STATICS::Funcs") + m[2], block)

    return re.sub(r"(?ms)^#define UHT_STATICS Z_Construct_UClass_\w+_Statics\n.*?^#undef UHT_STATICS$", adapt, cpp)


class _RegistrationPart:
    """Expose only the deferred registrar and views of UHT's original private tables."""
    def __init__(self, header, index, layout=None):
        self.entry = f"void UEClingRegisterFile_{index}()"
        self.declarations = [] if layout else [f'#include "{header.as_posix()}"']
        self.declarations.append(self.entry + ";")
        self.accessors = [layout] if layout else []

    def declare_class(self, name):
        self.declarations.extend([f"extern FClassRegistrationInfo Z_Registration_Info_UClass_{name};",
                                  f"UClass* Z_Construct_UClass_{name}(ETypeConstructPhase);"])

    def bind_class(self, name, native_super):
        declaration = f"const UEClingNative::FClassBinding& UEClingBinding_{name}()"
        self.accessors.append(f"{declaration} {{ static constexpr auto Binding = "
                              f"UEClingNative::BindingFor<{name}>(); return Binding; }}")
        if native_super:
            signature = f"UClass* UEClingSuper_{name}()"
            self.declarations.append(signature + ";")
            self.accessors.append(f"{signature} {{ return {name}::Super::StaticClass(); }}")
        return declaration + ";"

    def view(self, name, element, table):
        call = f"UEClingTable_{name}()"
        signature = f"TConstArrayView<{element}> {call}"
        self.declarations.append(signature + ";")
        view = (_native_function_view(table) if element == "UE::CodeGen::FClassNativeFunction"
                else f"MakeConstArrayView({table})")
        self.accessors.append(f"{signature} {{ return {view}; }}")
        return call

    def source(self, module, deferred):
        # The exported function has external C++ linkage inside this DLL.
        # Its FRegisterCompiledInInfo stays a function-local static.
        code = deferred.replace("static " + self.entry, self.entry, 1)
        if code == deferred:
            raise ValueError("Missing deferred UHT file registration")
        code = _native_function_views(code)
        return PropertyReload.package_part("\n".join([code, *self.accessors]), module)


def _append_structs(module, package, tables):
    """Reuse the active package. Never enqueue old types or touch old class bindings."""
    visits = "\n".join(f"    for (const auto& R : {table}) if (!Inspect(R)) return false;" for table in tables)
    return f'''
#if WITH_RELOAD
extern "C" __declspec(dllexport) bool UEClingAppendScriptStructs(const TCHAR* const* Names, int32 Count, bool bCommit)
{{
    if (!IsInGameThread() || IsGarbageCollecting() || !Names || Count <= 0 || {package}.OuterSingleton
        || GetActiveReloadInterface()) return false;
    UPackage* Package = FindPackage(nullptr, TEXT("/Script/{module}"));
    if (!Package || Package->GetName() != TEXT("/Script/{module}")) return false;
    TSet<FName> Pending;
    for (int32 I = 0; I < Count; ++I) Pending.Add(FName(Names[I]));
    if (Pending.Num() != Count) return false;
    TArray<const FStructRegisterCompiledInInfo*> Added;
    TMap<FStructRegistrationInfo*, UScriptStruct*> Existing;
    auto Inspect = [&](const FStructRegisterCompiledInInfo& R)
    {{
        if (!R.Info || R.Info->InnerSingleton || R.Info->OuterSingleton || !R.Name) return false;
        UObject* Found = FindObject<UObject>(Package, R.Name);
        if (Pending.Remove(FName(R.Name)))
        {{
            if (Found || !R.OuterRegister || !R.CreateCppStructOps) return false;
            Added.Add(&R);
        }}
        else
        {{
            UScriptStruct* Old = Cast<UScriptStruct>(Found);
            if (!Old || SIZE_T(Old->GetStructureSize()) != R.VersionInfo.Size) return false;
            Existing.Add(R.Info, Old);
        }}
        return true;
    }};
{visits}
    if (!Pending.IsEmpty() || Added.Num() != Count) return false;
    if (!bCommit) return true;
    {package}.OuterSingleton = Package;
    // A new field can itself be an old struct. Resolve that singleton before
    // asking UE to create the new type, so nested properties keep its identity.
    for (const auto& Pair : Existing) Pair.Key->InnerSingleton = Pair.Key->OuterSingleton = Pair.Value;
    for (const auto* R : Added)
        RegisterCompiledInInfo(TEXT("/Script/{module}"), nullptr, 0, R, 1, nullptr, 0, nullptr, 0);
    ProcessNewlyLoadedUObjects(FName(TEXT("{module}")));
    for (const auto* R : Added)
    {{
        UScriptStruct* Type = R->Info->OuterSingleton;
        if (!Type || Type != FindObject<UScriptStruct>(Package, R->Name)
            || SIZE_T(Type->GetStructureSize()) != R->VersionInfo.Size) return false;
    }}
    return true;
}}
#endif
'''


def _append_classes(module, package, units, ordered, class_checks, type_checks, type_bindings):
    """Use UHT's original per-file registrar for a single new class only."""
    if len(units) < 2:
        return ""
    eligible = {}
    for i, (header, _, cpp) in enumerate(units):
        names = [name for name, source, _, _ in ordered if source == header]
        if (len(names) == 1 and header.parent.name == "ScriptBlueprints" and names[0][1:] == header.stem
                and not re.search(r"\b(?:FStruct|FEnum)RegisterCompiledInInfo\s+\w+\[\]", cpp)):
            eligible[names[0]] = i
    if not eligible:
        return ""
    prepare, bind = [], []
    for i, (name, _, _, _) in enumerate(ordered):
        info = "Z_Registration_Info_UClass_" + name
        find = f'FindObject<UClass>(Package, TEXT("{name[1:]}"))'
        check = f"if (!{class_checks[i]}) return false;"
        prepare.append(f"    UClass* C{i} = {find};")
        if name in eligible:
            prepare.append(f'''    if (Path == FStringView(TEXT("/Script/{module}.{name[1:]}")))
    {{
        if (Register || {info}.InnerSingleton || {info}.OuterSingleton ||
            FindObject<UObject>(Package, TEXT("{name[1:]}"))) return false;
        Register = &UEClingRegisterFile_{eligible[name]};
    }}
    else {check}''')
            bind.append(f"    if (C{i}) UEClingNative::Bind({info}, C{i});")
        else:
            prepare.append('    ' + check)
            bind.append(f"    UEClingNative::Bind({info}, C{i});")
    prepare.extend(type_checks)
    bind.extend(type_bindings)
    return f'''
#if WITH_RELOAD
extern "C" __declspec(dllexport) bool UEClingAppendScriptClass(const TCHAR* Name, bool bCommit)
{{
    if (!IsInGameThread() || IsGarbageCollecting() || !Name || {package}.OuterSingleton
        || GetActiveReloadInterface()) return false;
    UPackage* Package = FindPackage(nullptr, TEXT("/Script/{module}"));
    if (!Package || Package->GetName() != TEXT("/Script/{module}")) return false;
    const FStringView Path(Name);
    void (*Register)() = nullptr;
    TArray<UEClingNative::FReplacement> Plan;
{chr(10).join(prepare)}
    if (!Register) return false;
    if (!bCommit) return true;
    {package}.OuterSingleton = Package;
{chr(10).join(bind)}
    // Old classes retain their constructors, destructors and methods.
    // Bind the new image's references before constructing the new CDO.
    Register();
    ProcessNewlyLoadedUObjects(FName(TEXT("{module}")));
    UClass* Added = FindObject<UClass>(nullptr, Name);
    return Added && Added->GetOutermost() == Package && Added->HasAllClassFlags(CLASS_Constructed | CLASS_Native);
}}
#endif
'''


def _adapt(module, units, init, bridge, *, structures=None, sources=None, split=None, version=None):
    if sources is None:
        sources = {h: h.read_text(encoding="utf-8-sig") for h, _, _ in units}
    package = "Z_Registration_Info_UPackage__Script_" + module
    if structures is None:
        structures = []
    names, ordered = {}, []
    for header, generated, cpp in units:
        local = dict(re.findall(r"\bDECLARE_CLASS2?\(\s*(\w+)\s*,\s*(\w+)\s*,", generated))
        order = re.findall(r"(?m)^FClassRegistrationInfo Z_Registration_Info_UClass_(\w+);", cpp)
        if len(order) != len(local) or set(order) != local.keys() or names.keys() & local.keys():
            raise ValueError(f"{header}:1: unable to identify all script class registrations")
        names.update(local)
        tokens = list(_tokens(sources[header]))
        ordered.extend((name, header, tokens, cpp) for name in order)
        # R.Name in the local table is authoritative. A generated file also
        # contains extern declarations for imported native and sibling types.
        for table in re.findall(r'\bFStructRegisterCompiledInInfo\s+ScriptStructInfo\[\]\s*=\s*\{(.*?)\};', cpp, re.S):
            entries = re.findall(r'\{\s*Z_Construct_UScriptStruct_(\w+)\s*,[^,]*,\s*TEXT\("(\w+)"\)', table)
            if not entries or len(entries) != table.count('CONSTRUCT_RELOAD_VERSION_INFO'):
                raise ValueError(f"{header}:1: unsupported UHT struct registration format")
            for cpp_name, short_name in entries:
                line = next((t.line for t in tokens if t.text == cpp_name and t.kind == "identifier"), None)
                if not line:
                    raise ValueError(f"{header}:1: cannot locate declaration for {cpp_name}")
                structures.append(dict(path=f"/Script/{module}.{short_name}", source=dict(path=str(header), line=line)))
    classes, bindings, checks, class_entries = [], [], [], []
    class_checks = []
    declarations = []
    layout = None
    if version is not None and split is not None and len(units) > 1 and ordered:
        init, data = split_package_version(init, module)
        if data:
            layout, marker, _ = bridge.partition("// UECLING_END_CLASS_BINDING")
            if not marker or not layout or "@CLASS_BINDINGS@" not in bridge:
                raise ValueError("Missing UECling class binding declarations")
            version.append(data)
    per_header = ({h: _RegistrationPart(h, i, layout) for i, (h, _, _) in enumerate(units)}
                  if split is not None and len(units) > 1 else {})
    if package not in init or not (ordered or structures) or (ordered and ordered[0][1] != units[0][0]):
        raise ValueError(f"{units[0][0]}:1: expected a script UCLASS or USTRUCT and a UE 5.9 Params registration")
    for n, (name, header, tokens, cpp) in enumerate(ordered):
        if not re.fullmatch(r"[AU][A-Za-z0-9_]+", name):
            raise ValueError(f"Unsupported UHT class name {name}")
        loc = next((t.line for t in tokens if t.text == name and t.kind == "identifier"), None)
        if not loc:
            raise ValueError(f"{header}:1: cannot locate declaration for {name}")
        classes.append(dict(path=f"/Script/{module}.{name[1:]}", source=dict(path=str(header), line=loc)))
        info = f"Z_Registration_Info_UClass_{name}"
        struct = f"Z_Construct_UClass_{name}_Statics"
        section = cpp.partition("#define UHT_STATICS " + struct + "\n")[2].partition("#undef UHT_STATICS")[0]
        if not section:
            raise ValueError(f"Unsupported UHT class layout for {name}")
        funcs = f"MakeConstArrayView({struct}::Funcs)" if "FClassNativeFunction Funcs[]" in section else "{}"
        if per_header:
            part = per_header[header]
            part.declare_class(name)
            if funcs != "{}":
                funcs = part.view(name, "UE::CodeGen::FClassNativeFunction", f"{struct}::Funcs")
        base = names[name]
        parent = (f'FindObject<UClass>(Package, TEXT("{base[1:]}"))' if base in names
                  else f"{name}::Super::StaticClass()")
        if layout:
            declarations.append(per_header[header].bind_class(name, base not in names))
            if base not in names:
                parent = f"UEClingSuper_{name}()"
        class_entries.append((name, parent, funcs))
        obj = 'Existing' if not n else f'FindObject<UClass>(Package, TEXT("{name[1:]}"))'
        check = PropertyReload.native_call("CheckClass", name, f"C{n}, {parent}, {info}, {funcs}, Plan", bool(layout))
        class_checks.append(check)
        checks.append(f"    UClass* C{n} = {obj};\n    if (!{check}) return false;")
        binding = f"    UEClingNative::Bind({info}, C{n});"
        if "UEClingAutoActivate" in sources[header]:
            # Existing services detach only when their implementation image
            # changes. Their next instance must use that image's constructor.
            adopt = PropertyReload.native_call("AdoptConstructor", name, info, bool(layout))
            binding += f'\n    if (C{n}->GetBoolMetaData(TEXT("UEClingAutoActivate"))) {adopt};'
        bindings.append(binding)
    # Keep each file's registrar deferred until the entire package is accepted.
    # UHT can repeat a parent header in the child's gen.cpp using the
    # module-relative spelling. Only rewrite the exact script inputs in
    # this private registration TU, never the user's include directives.
    base = Path(os.path.commonpath([str(h.parent) for h, _, _ in units]))
    authored = {h.relative_to(base).as_posix(): h for h, _, _ in units}
    def absolute_includes(text):
        def replace(match):
            target = authored.get(match[1].replace("\\", "/"))
            return f'#include "{target.as_posix()}"' if target else match[0]
        return re.sub(r'(?m)^#include "([^"]+)"', replace, text)
    parts = ['#include "UObject/GarbageCollection.h"', '#include "UObject/Reload.h"',
             _defer(absolute_includes(init), "Package")]
    calls, struct_tables, enum_bindings = [], [], []
    schema_bindings = bindings.copy()
    for i, (header, _, cpp) in enumerate(units):
        # UHT can emit the path relative to BaseDirectory for nested headers.
        refs = [p for p in re.findall(r'(?m)^#include "([^"]+)"', cpp) if Path(p).name == header.name]
        if len(refs) != 1:
            raise ValueError(f"Missing authored header {header.name} in UHT output")
        cpp = absolute_includes(cpp.replace(f'#include "{refs[0]}"', f'#include "{header.as_posix()}"'))
        suffix = f"_{i}" if len(units) > 1 else ""
        deferred = _defer(cpp, "File", suffix)
        calls.append(f"    UEClingRegisterFile{suffix}();")
        # Reuse installed enums and structs without re-running registration.
        for table, ue_type in (("ScriptStructInfo", "UScriptStruct"), ("EnumInfo", "UEnum")):
            if f" {table}[] " not in cpp:
                continue
            ident = re.findall(r"#define UHT_STATICS (Z_CompiledInDeferFile_\w+)", cpp)
            if len(ident) != 1:
                raise ValueError("Missing UHT script type table")
            scope = ident[0] + "::" + table
            if per_header:
                element = "FStructRegisterCompiledInInfo" if ue_type == "UScriptStruct" else "FEnumRegisterCompiledInInfo"
                scope = per_header[header].view(f"{table}_{i}", element, scope)
            if ue_type == "UScriptStruct":
                struct_tables.append(scope)
            checks.append(f'''    for (const auto& R : {scope})
    {{
        if (!FindObject<{ue_type}>(Package, R.Name)) return false;
    }}''')
            bind = f"UEClingNative::Bind(*R.Info, FindObject<{ue_type}>(Package, R.Name));"
            loop = f"    for (const auto& R : {scope})\n    {{\n        "
            bindings.append(loop + bind + "\n    }")
            if ue_type == "UEnum":
                enum_bindings.append(bindings[-1])
            skip = "if (&R != Selected) " if ue_type == "UScriptStruct" else ""
            schema_bindings.append(loop + skip + bind + "\n    }")
        if per_header:
            part = per_header[header]
            split.append(part.source(module, deferred))
            parts.extend(part.declarations)
        else:
            parts.append(deferred)
    if len(units) > 1:
        parts.append("static void UEClingRegisterFile()\n{\n" + "\n".join(calls) + "\n}")
    if struct_tables:
        parts.append(_append_structs(module, package, struct_tables))
    if not ordered:
        # Struct-only script assets still have a package and a registrar.
        # Reuse the binding helpers, never manufacture a dummy UObject.
        helpers = bridge.partition('extern "C" __declspec(dllexport) UClass* UEClingInstallTypedScript()')[0]
        parts.append(helpers.replace("@CLASS_BINDINGS@", ""))
        parts.append(NativeMigration.exports(module, package, [], struct_tables, enum_bindings, False))
        parts.append(f'''
extern "C" __declspec(dllexport) bool UEClingInstallScriptStructs()
{{
    if (!IsInGameThread() || IsGarbageCollecting() || FindPackage(nullptr, TEXT("/Script/{module}")))
        return false;
    UEClingRegisterPackage();
    UEClingRegisterFile();
    ProcessNewlyLoadedUObjects(FName(TEXT("{module}")));
    return {package}.OuterSingleton != nullptr;
}}
''')
        return PropertyReload.package_source("\n".join(parts), module, package), classes
    primary = ordered[0][0]
    for tag, value in dict(MODULE=module, CLASS_BINDINGS="\n".join(declarations),
                           PRIMARY="Z_Registration_Info_UClass_"+primary,
                           NAME=primary[1:], PACKAGE=package, CHECKS="\n".join(checks),
                           BINDINGS="\n".join(bindings)).items():
        bridge = bridge.replace("@"+tag+"@", value)
    # Per-class checks and bindings precede the immutable structs and enums.
    bridge += PropertyReload.exports(primary, module, native=True, classes=class_entries, detached=bool(layout),
                                     type_checks="\n".join(checks[len(classes):]),
                                     type_bindings="\n".join(bindings[len(classes):]))
    bridge += _append_classes(module, package, units, ordered, class_checks, checks[len(classes):],
                              bindings[len(classes):])
    bridge += NativeMigration.exports(module, package, class_entries, struct_tables, enum_bindings, bool(layout))
    if struct_tables and any("UEClingSchemaOnly" in sources[h] for h, _, _ in units):
        bridge += PropertyReload.schema_exports(module, package, checks, schema_bindings, struct_tables, class_entries,
                                                detached=bool(layout))
    return PropertyReload.package_source("\n".join([*parts, bridge]), module, package), classes


def _core_only(header, index, source=None):
    # Only narrow an explicit, self-contained Core/CoreUObject include list.
    # No includes are inferred, added to the script or reordered here.
    roots = [Path(index.modules[name]["Directory"]) / "Public" for name in ("Core", "CoreUObject")]
    for token in _tokens(source if source is not None else header.read_text(encoding="utf-8-sig")):
        if token.kind != "directive" or not re.match(r"\s*#\s*include", token.text):
            continue
        match = re.fullmatch(r'\s*#\s*include\s*"([^"]+)"\s*(?://.*)?', token.text)
        if not match:
            return False
        name = match[1]
        if name == header.stem + ".generated.h":
            continue
        if (Path(name).anchor or ".." in Path(name).parts or (header.parent/name).is_file()
                or not any((root/name).is_file() for root in roots)):
            return False
    return True


# The plan, receipts and native manifest repeat the same path spellings.
# Share immutable Path objects only. Read and compare fresh receipts every time.
_header_path = lru_cache(maxsize=4096)(Path)


def _check_reads(plan, expected, native=None):
    # Only accept the complete set from this pass, including script headers.
    # Each action gets its own new directory. A missing receipt is an error.
    receipt = plan.with_suffix(".reads.json")
    cached = plan.with_suffix(".cached.json")
    try:
        raw = json.loads(receipt.read_bytes())
        actual = {_header_path(k): v.lower() for k, v in raw.items()}
        expected = {_header_path(k): v for k, v in expected.items()}
        restored = json.loads(cached.read_bytes()) if native is not None else []
        if not isinstance(restored, list) or len(set(restored)) != len(restored):
            raise ValueError("Invalid UHT input cache receipt")
        restored = list(map(_header_path, restored))
    except (OSError, AttributeError, TypeError, ValueError) as error:
        raise ValueError("UHT did not report a complete source snapshot") from error
    allowed = {_header_path(k): v for k, v in (native or {}).items()}
    for path in restored:
        if path not in allowed or allowed[path] != expected.get(path):
            raise ValueError(f"UHT restored an unverified header: {path}")
        # If UHT also requested the source text, its actual digest must match.
        actual.setdefault(path, allowed[path])
    if actual != expected:
        changed = next((p for p in expected if actual.get(p) != expected[p]), None)
        changed = changed or next(p for p in actual if p not in expected)
        raise ValueError(f"UHT read a different input than planned: {changed}")
    receipt.unlink()
    if native is not None:
        cached.unlink()
    return len(restored)


@contextmanager
def _locked_inputs(expected):
    # Native parse archives and the legacy UBT command have no byte-level
    # read receipts. Deny writes and deletion until the reader is finished.
    from BinaryUsn import kernel, open_read
    with ExitStack() as stack:
        for name, value in expected.items():
            try:
                stack.callback(kernel.CloseHandle, open_read(name, 1))  # FILE_SHARE_READ
                if hashlib.sha256(Path(name).read_bytes()).hexdigest() != value:
                    raise ValueError(f"UHT input changed before UBT started: {name}")
            except OSError as error:
                raise ValueError(f"UHT cannot hold a read-only input for UBT: {name}") from error
        yield


def _archive_paths(stack, root, count):
    # UE can end its worker job without running Python shutdown handlers.
    # Keep only compressed bytes between requests. UHT needs actual files
    # during Run, so create them in a fresh directory for that call only.
    temp = stack.enter_context(tempfile.TemporaryDirectory(dir=root, prefix="uht-", ignore_cleanup_errors=True))
    paths = [Path(temp)/str(i)/".inputcache.data" for i in range(count)]
    for path in paths:
        path.parent.mkdir()
    return paths


def _archive_manifest(original, paths, reading):
    # UHT writes caches even for SaveExportedHeaders=False. Redirect every
    # native output. The script output is already unique to this invocation.
    modules = [dict(m, OutputDirectory=str(p.parent), GeneratedCPPFilenameBase=str(p.parent/(m["Name"]+".gen")))
               for m, p in zip(original["Modules"][:-1], paths, strict=True)]
    settings = dict(original["TargetSettings"], EnableInputCacheRead=reading, EnableInputCacheWrite=not reading)
    return dict(original, Modules=modules+original["Modules"][-1:], TargetSettings=settings)


def _cache_key(data, stamp, observed):
    # Include the ordered native closure, options and actual content. Never
    # use the timestamp comparison inside UhtHeaderFile as a proof of validity.
    script = dict(data["Modules"][-1], OutputDirectory="", GeneratedCPPFilenameBase="")
    stable = dict(data, ExternalDependenciesFile="", Modules=[*data["Modules"][:-1], script])
    return hashlib.sha256(json.dumps([stamp, stable, observed], sort_keys=True).encode()).hexdigest()


def _write_plan(plan, data, expected):
    content = json.dumps(data).encode("utf-8")
    plan.write_bytes(content)
    expected[str(plan)] = hashlib.sha256(content).hexdigest()


def _host_pass(build, host, dotnet, ubt, project, plan, stamp, log, data, expected, native):
    with ExitStack() as stack:
        paths = []
        reading = False
        if native and os.getenv("UECLING_UHT_INPUT_CACHE", "on").lower() not in ("0", "off"):
            key = _cache_key(data, stamp, native)
            previous = host.native_inputs
            paths = _archive_paths(stack, build.cache, len(data["Modules"])-1)
            if previous and previous[0] == key:
                try:
                    digests = {}
                    for path, (digest, content) in zip(paths, previous[1], strict=True):
                        path.write_bytes(content)
                        digests[str(path)] = digest
                    stack.enter_context(_locked_inputs(digests))
                    reading = True
                except (OSError, ValueError):
                    build.report("UHT native archive changed or unavailable. Rebuilding from source.")
                    host.native_inputs = None
                    paths = _archive_paths(stack, build.cache, len(paths))
        _write_plan(plan, _archive_manifest(data, paths, reading) if paths else data, expected)
        try:
            status = host.run(build, dotnet, ubt, project, plan, stamp, log)
        except ValueError as error:
            raise OSError("Malformed UHT host response") from error
        finally:
            if paths and not reading:
                # The stock writer also creates a script archive. Never keep
                # it alongside the reusable native inputs.
                (plan.parent/"uht"/".inputcache.data").unlink(missing_ok=True)
        if status == 2:
            raise OSError("UHT could not deserialize the native input cache")
        if status:
            return status
        count = _check_reads(plan, expected, native if reading else {})
        build.report(f"UHT verified reads={len(expected)-count} native_restored={count}")
        if paths and not reading:
            try:
                blobs = [path.read_bytes() for path in paths]
            except OSError:
                build.report("UHT native input cache incomplete. Keeping the verified text result.")
            else:
                host.native_inputs = key, tuple((hashlib.sha256(blob).hexdigest(), blob) for blob in blobs)
                build.report(f"UHT native cache created modules={len(paths)} bytes={sum(map(len, blobs))}")
        return status


def _run(build, dotnet, ubt, project, plan, stamp, data, expected, native):
    from NativeUhtHost import environment
    log = plan.with_name("generator.log")
    host = getattr(build, "uht_host", None)
    if host is not None:
        try:
            if getattr(build, "resident_mode", None) and host.disabled_resident != stamp:
                import ResidentUht
                if ResidentUht.eligible(data, native):
                    status = ResidentUht.run(build, host, dotnet, ubt, project, plan, stamp, log,
                                             data, expected, native)
                    if status is not None:
                        return status, log
            status = _host_pass(build, host, dotnet, ubt, project, plan, stamp, log, data, expected, native)
        except (OSError, subprocess.TimeoutExpired) as error:
            host.close()
            build.report(f"UHT host unavailable ({error}). Retrying with the engine's UBT.")
        else:
            return status, log
    _write_plan(plan, data, expected)  # The stock fallback always parses source.
    with _locked_inputs(expected), log.open("w", encoding="utf8") as stream:
        build.report(f"UHT guarded UBT inputs={len(expected)}")
        try:
            # In 5.8 UBT and UnrealHeaderToolMode both open -Log=, so the
            # second writer tries to rotate a file already in use. Capture
            # both streams in this job's generator.log on all versions.
            result = subprocess.run([dotnet, ubt, "-Mode=UnrealHeaderTool", project, plan,
                "-NoGoWide", "-NoLog"], cwd=plan.parent,
                env=environment(dotnet), stdout=stream, stderr=subprocess.STDOUT,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0), timeout=180)
        except subprocess.TimeoutExpired as error:
            raise ValueError(f"UHT timed out. See {log}") from error
    return result.returncode, log


def _native_headers(modules):
    """Return the read-only headers from the exact pass submitted to UHT."""
    from NativeUhtPlan import FIELDS
    result = {}
    for entry in modules:
        if entry.get("SaveExportedHeaders", True):
            raise ValueError("Expected read-only native UHT modules")
        for group in FIELDS:
            for name in entry.get(group, ()):
                path = _header_path(name)
                if not path.is_absolute():
                    raise ValueError(f"Expected an absolute native UHT header path: {name}")
                result.setdefault(path, None)
    return list(result)


def native_matches(build, expected):
    if build.native_search:
        return build.native_search.uht_headers().verify(expected)
    return all(hashlib.sha256(Path(k).read_bytes()).hexdigest() == v for k, v in expected.items())


def _registration_config(data):
    """Keep in sync with ClingFileScriptStartup.cpp. Never rewrite a project ini."""
    if b"\0" in data or re.search(rb"\\[ \t]*\r?\n", data):
        return data
    section = False
    lines = data.split(b"\n")
    for i, raw in enumerate(lines):
        line = raw.removesuffix(b"\r")
        if i == 0:
            line = line.removeprefix(b"\xef\xbb\xbf")
        if line.lstrip(b" \t").startswith(b"["):
            section = line == b"[/Script/EngineSettings.GameMapsSettings]"
        elif section and re.fullmatch(rb"(EditorStartupMap|GameDefaultMap)=/[A-Za-z0-9_./-]+", line):
            lines[i] = line.partition(b"=")[0] + b"=/UECling/Map" + raw[len(line):]
    return b"\n".join(lines)


def _project_engine_stamp(path):
    try:
        data = path.read_bytes()
    except FileNotFoundError:
        return None
    return hashlib.sha256(_registration_config(data)).hexdigest()


class _ProjectEngineChanged(ValueError):
    """DefaultEngine.ini changed after this UHT action's inputs were captured."""


def generate(build, declaration, header, modules, additional=(), *, split=False):
    # On a clean project an editor plugin can write its defaults during the
    # first background build. Never publish that in-flight registration.
    # Recreate the complete action key with the new settings exactly once.
    additional = tuple(additional)
    try:
        return _generate_once(build, declaration, header, modules, additional, split=split)
    except _ProjectEngineChanged:
        build.report("DefaultEngine.ini changed during UHT. Retrying registration once with fresh settings.")
        return _generate_once(build, declaration, header, modules, additional, split=split)


def _generate_once(build, declaration, header, modules, additional, *, split):
    from ResolveUeModules import target_index
    import NativeUhtHost
    import NativeUhtPlan
    index = target_index(build, modules)
    project = Path(index.target["ProjectFile"]).resolve(strict=True)
    engine = Path(index.modules["Core"]["Directory"]).resolve(strict=True).parents[2]
    ubt = engine/"Binaries/DotNET/UnrealBuildTool/UnrealBuildTool.dll"
    dotnet = engine/"Binaries/ThirdParty/DotNet/10.0/win-x64/dotnet.exe"
    module = declaration["module"]
    manifest = build.path(modules["uht"])
    original = index.manifest
    if original["TargetName"] != index.target["Name"] or original["TargetSettings"].get("CompiledInObjectFormat") != "Params":
        raise ValueError("Native script reflection requires a matching UE 5.9 Params Editor target")
    bridge = Path(__file__).with_name("NativeUhtBridge.inl").resolve()
    host_inputs = [project, ubt, ubt.with_name("EpicGames.UHT.dll"), dotnet, engine/"Build/Build.version",
                   Path(NativeUhtHost.__file__).resolve(), NativeUhtHost.SOURCE]
    mode = os.environ.get("UECLING_RESIDENT_UHT", "off")
    if (mode in ("on", "verify") and getattr(build, "uht_host", None) is not None
            and os.environ.get("UECLING_SERIAL_BUILD") != "1"
            and os.environ.get("UECLING_UHT_INPUT_CACHE", "on").lower() not in ("off", "0")):
        import ResidentUht
        if ResidentUht.SEED.is_file() and ResidentUht.HOST.is_file():
            host_inputs.extend([ResidentUht.ADAPTER, ResidentUht.SEED, ResidentUht.HOST])
            build.resident_mode = mode
        else:
            build.report("UHT resident sources unavailable. Using stock UHT.")
    # UE 5.9 UhtConfigImpl.ProjectSpecificConfigs does not consume map asset
    # paths. Keep a separate key so this exception never weakens the generic
    # input digest table (e.g. a C++ file can itself include an ini).
    project_engine = project.parent/"Config/DefaultEngine.ini"
    engine_stamp = _project_engine_stamp(project_engine)
    for ini in [project.parent/"Config/DefaultEditor.ini",
                engine/"Config/BaseEngine.ini", engine/"Config/BaseEditor.ini"]:
        if ini.is_file():
            host_inputs.append(ini)
    stamp = hashlib.sha256(json.dumps([build.snapshot(host_inputs), engine_stamp]).encode()).hexdigest()
    export = build.path(modules["ubt"])
    dependencies = export.with_name(NativeUhtPlan.INDEX)
    headers = [header, *additional]
    inputs = [*headers, manifest, export, Path(__file__).resolve(), bridge,
              Path(PropertyReload.__file__).resolve(), Path(NativeMigration.__file__).resolve(), Path(NativeUhtPlan.__file__).resolve(), Path(__file__).with_name("TypedReflectionDiscovery.py"), *host_inputs]
    force_full = os.environ.get("UECLING_UHT_FULL_TARGET") == "1"
    if not force_full and dependencies.is_file():
        inputs.append(dependencies)
    key = dict(backend="UE5.9-UHT", module=module, full=force_full, split=split, project_engine=engine_stamp,
               headers=list(map(str, headers)), inputs=build.snapshot(inputs))
    detach = split and os.getenv("UECLING_PACKAGE_DISPATCH", "on").lower() not in ("0", "off")
    if detach:
        key["package_dispatch"] = 1
    if getattr(build, "resident_mode", None):
        key["resident"] = build.resident_mode

    def output(destination):
        # Select declarations, derive source lines and decide schema support
        # from the exact bytes in the action key, even across an editor save.
        sources = {}
        for p in headers:
            contents = p.read_bytes()
            if hashlib.sha256(contents).hexdigest() != key["inputs"][str(p)]:
                raise ValueError(f"Script header changed before UHT: {p}")
            sources[p] = contents.decode("utf-8-sig").replace("\r\n", "\n").replace("\r", "\n")
        graph = None
        passes = []
        if dependencies in inputs:
            try:
                native = NativeUhtPlan.load(dependencies, key["inputs"][str(dependencies)],
                                            key["inputs"][str(manifest)], tuple(modules.get("engine_move", ())))
                subset = native.select("\n".join(sources.values()), original["Modules"])
                graph = native
                passes.append(("core" if len(subset) == 1 else "indexed", subset))
            except (OSError, ValueError) as error:
                build.report(f"UHT dependency index unavailable ({error}). Using the complete target.")
        elif not force_full and all(_core_only(p, index, sources[p]) for p in headers):
            passes.append(("core", [m for m in original["Modules"] if m["Name"] == "CoreUObject"]))
        passes.append(("target", None))
        for scope, selection in passes:
            working = destination/scope
            folder = working/"uht"
            folder.mkdir(parents=True)
            plan = working/"script.uhtmanifest"
            data = make_manifest(original, module, header, working, additional)
            if selection is not None:
                # Every original entry stays read-only, including full CoreUObject.
                data["Modules"] = [dict(m, SaveExportedHeaders=False) for m in selection] + data["Modules"][-1:]
            build.report(f"UHT scope={scope} native_modules={len(data['Modules']) - 1}")
            # A manifest binds file names, not the contents of a native base
            # class. Use the final selected closure (including target fallback).
            native_headers = _native_headers(data["Modules"][:-1])
            observed = build.snapshot(native_headers)
            expected = {**observed, **{str(p): key["inputs"][str(p)] for p in headers}}
            status, log = _run(build, dotnet, ubt, project, plan, stamp, data, expected,
                               observed if selection is not None else {})
            if not status:
                break
            if selection is not None:
                if graph and any(graph.missing_only(p, log) for p in headers):
                    build.report("UHT rejected an unknown type absent from this target's reflection index.")
                    break
                build.report(f"Reduced UHT failed ({log}). Retrying with the complete target.")
        build.record_log(log)
        if status:
            raise ValueError(f"UHT failed. See {log}")
        for p in headers:
            if hashlib.sha256(p.read_bytes()).hexdigest() != key["inputs"][str(p)]:
                raise ValueError(f"Script header changed while UHT was running: {p}")
        if engine_stamp != _project_engine_stamp(project_engine):
            raise _ProjectEngineChanged("Project engine settings changed while UHT was running")
        if not native_matches(build, observed):
            raise ValueError("A native header changed while UHT was running")

        def read(name):
            return (folder/name).read_text(encoding="utf-8-sig")
        units = [(p, read(p.stem+".generated.h"), read(p.stem+".gen.cpp")) for p in headers]
        structs, pieces, version = [], [], []
        cpp, classes = _adapt(module, units, read(module+".init.gen.cpp"), bridge.read_text(encoding="utf-8"),
                              structures=structs, sources=sources, split=pieces if split else None,
                              version=version if detach else None)
        (destination/"include").mkdir()
        outputs = {}
        for i, (path, generated, _) in enumerate(units):
            inc = destination/"include"/(path.stem+".generated.h")
            inc.write_text(PropertyReload.package_header(generated, module), encoding="utf-8", newline="\n")
            outputs["header" if not i else f"header{i}"] = inc
        source = destination/"registration"/(header.stem+".generated.cpp")
        source.parent.mkdir()
        source.write_text(cpp, encoding="utf-8", newline="\n")
        glue = cpp.encode("utf-8")
        if pieces:
            (destination/"parts").mkdir()
            for i, (path, text) in enumerate(zip(headers, pieces, strict=True)):
                part = destination/"parts"/(path.stem+".generated.cpp")
                part.write_text(text, encoding="utf-8", newline="\n")
                outputs[f"part{i}"] = part
            if version:
                version_path = destination/"version"/"PackageVersion.cpp"
                version_path.parent.mkdir()
                version_path.write_text(version[0], encoding="utf-8", newline="\n")
                outputs["package_version"] = version_path
            glue = json.dumps([cpp, *pieces, *version], ensure_ascii=False).encode("utf-8")
        metadata = destination/"metadata.json"
        warmup = None
        if selection is not None and getattr(build, "resident_mode", None) == "on":
            warmup = dict(modules=[m["Name"] for m in selection], seed=_cache_key(data, stamp, observed))
        metadata.write_text(json.dumps(dict(warmup=warmup, classes=classes, structs=structs, source=(classes or structs)[0]["source"], defaults={},
            fields=[], additive_base_header_sha256="", compatibility_header_sha256=key["inputs"][str(header)],
            glue_abi_sha256=hashlib.sha256(glue).hexdigest())), encoding="utf-8")
        return dict(source=source, metadata=metadata, **outputs), [*inputs, *native_headers]

    action = "generate-"+declaration["id"]
    # Warm the per-job digest table only from a complete journal interval.
    # No cursor survives an Editor restart. The on-disk action is independently
    # bound to the selected native inputs by Build.prepare_action.
    primed = set()
    if build.native_search:
        for name, value in build.native_search.uht_headers().reusable().items():
            if name not in build.hashes:
                build.hashes[name] = value
                primed.add(name)
    result = build.action(action, key, output, source=header)
    # A hint for submission order only. Never infer a dependency or a hit
    # from a source stem. The scanner still validates every action.
    scans = getattr(build, "scan_pool", None)
    if scans is not None:
        current = {p: key["inputs"][str(p)] for p in headers}
        previous = getattr(scans, "script_headers", None)
        if previous:
            build.changed_script_stems = {p.stem.casefold() for p, digest in current.items()
                                          if previous.get(p) != digest}
        scans.script_headers = current
    # record_action carries the same verified input list on hits and misses.
    # Check those headers again after compiling and linking the candidate.
    build.native_uht_headers = {k: build.hashes[k] for k in build.actions[action]["inputs"]
                                if k not in key["inputs"]}
    if (getattr(build, "uht_startup", None) is not None and getattr(build, "resident_mode", None) == "on"
            and action not in build.built_actions):
        import ResidentUht
        ResidentUht.prime(build, dotnet, ubt, project, stamp, original, headers, key, result["metadata"])
    for name in primed.difference(build.native_uht_headers):
        del build.hashes[name]
    build.report(f"UHT native headers={len(build.native_uht_headers)} "
                 f"journal_hits={len(primed.intersection(build.native_uht_headers))}")
    return result
