"""Generate stock UE 5.9 native registration for an explicitly selected script header."""

import argparse
import hashlib
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

from TypedReflectionDiscovery import read_ast, scan_header
import PropertyReload


# The suffix selects the UE property class, parameter type and generation flag.
PROPERTY_KINDS = {"int32": "Int", "float": "Float"}


def quoted(value):
    return json.dumps(value, ensure_ascii=False)


def metadata(symbol, pairs):
    if not pairs:
        return '', 'METADATA_PARAMS(0, nullptr)'
    values = ', '.join(f'{{{quoted(key)}, {quoted(value)}}}' for key, value in pairs)
    declaration = f'#if WITH_METADATA\nstatic constexpr FMetaDataPairParam {symbol}[] = {{{values}}};\n#endif\n'
    return declaration, f'METADATA_PARAMS(UE_ARRAY_COUNT({symbol}), {symbol})'


def checksum(value):
    return f'0x{hashlib.sha256(value.encode()).hexdigest()[:8]}u'


def generated_class_header(scan, file_id, module):
    name = scan['class_name']
    factory = f'Z_Construct_UClass_{name}'
    methods = [f'DECLARE_FUNCTION(exec{method["name"]});' for method in scan['functions'] if 'name' in method]
    body = [
        'public:', *methods,
        f'DECLARE_CLASS2({name}, {scan["base_name"]}, COMPILED_IN_FLAGS(0), CASTCLASS_None, '
        f'TEXT("/Script/{module}"), {factory})',
        f'DECLARE_SERIALIZER({name})',
        f'{name}(const FObjectInitializer& ObjectInitializer = FObjectInitializer::Get());',
        f'{name}(const {name}&) = delete;',
        f'{name}({name}&&) = delete;',
        f'DECLARE_VTABLE_PTR_HELPER_CTOR(NO_API, {name});',
        f'DEFINE_VTABLE_PTR_HELPER_CTOR_CALLER({name});',
        f'DEFINE_DEFAULT_OBJECT_INITIALIZER_CONSTRUCTOR_CALL({name})',
        f'virtual ~{name}();',
        'private:', f'friend struct {factory}_Statics;',
    ]
    continuation = ' ' + chr(92) + '\n    '
    expansion = continuation.join(body)
    return f'''struct {factory}_Statics;
UClass* {factory}(ETypeConstructPhase Phase);

#define {file_id}_{scan['uclass_line']}_PROLOG
#define {file_id}_{scan['body_line']}_GENERATED_BODY \\
    {expansion}
'''


def generated_header(scans, module):
    path = scans[0]['path']
    file_id = f'FID_{module}_{path.stem}_h'
    classes = '\n'.join(generated_class_header(scan, file_id, module) for scan in scans)
    return PropertyReload.package_header(f'''#pragma once

#include "UObject/ObjectMacros.h"
#if __has_include("UObject/ReflectedTypeAccessors.h")
#include "UObject/ReflectedTypeAccessors.h"
#endif
#include "UObject/ScriptMacros.h"

{classes}
#undef CURRENT_FILE_ID
#define CURRENT_FILE_ID {file_id}
''', module)


def function_flags(method):
    flags = 'FUNC_Native | FUNC_Public | FUNC_BlueprintCallable'
    if 'BlueprintPure' in method['flags']:
        flags += ' | FUNC_BlueprintPure'
    if method['is_const']:
        flags += ' | FUNC_Const'
    return flags


def generate_function(name, method):
    key = method['name']
    frame = f'F{key}Parameters'
    field_names = [param['name'] for param in method['parameters']]
    fields = '\n'.join(f'    int32 {field};' for field in [*field_names, 'ReturnValue'])
    properties = []
    property_rows = []
    for field in [*field_names, 'ReturnValue']:
        prop = f'{key}_{field}'
        flags = 'CPF_Parm | CPF_OutParm | CPF_ReturnParm' if field == 'ReturnValue' else 'CPF_Parm'
        properties.append(f'''static const FIntPropertyParams {prop} = {{
    {quoted(field)}, nullptr, {flags}, EPropertyGenFlags::Int, nullptr, nullptr,
    1, STRUCT_OFFSET({frame}, {field}), METADATA_PARAMS(0, nullptr)
}};''')
        property_rows.append(f'    reinterpret_cast<const FPropertyParamsBase*>(&{prop}),')

    category = [('Category', method['category'])] if method['category'] is not None else []
    meta, params = metadata(f'{key}Metadata', category)
    flags = function_flags(method)
    declarations = '\n'.join(properties)
    rows = '\n'.join(property_rows)
    registration = f'''struct {frame}
{{
{fields}
}};
{declarations}
static const FPropertyParamsBase* const {key}Properties[] = {{
{rows}
}};
{meta}UFunction* Construct{key}(ETypeConstructPhase)
{{
    static UFunction* Function = nullptr;
    if (!Function)
    {{
        static const FFunctionParams Params = {{{{
            (FTypeConstructFunc*)Z_Construct_UClass_{name}, nullptr, {quoted(key)},
            {key}Properties, UE_ARRAY_COUNT({key}Properties), sizeof({frame}),
            RF_Public | RF_Transient | RF_MarkAsNative, {flags}, 0, 0, {params}
        }}}};
        ConstructUFunction(&Function, Params);
    }}
    return Function;
}}
'''
    pop = '\n'.join(f'    P_GET_PROPERTY(FIntProperty, Z_Param_{field});' for field in field_names)
    args = ', '.join(f'Z_Param_{field}' for field in field_names)
    thunk = f'''DEFINE_FUNCTION({name}::exec{key})
{{
{pop}
    P_FINISH;
    P_NATIVE_BEGIN;
    *static_cast<int32*>(RESULT_PARAM) = P_THIS->{key}({args});
    P_NATIVE_END;
}}
'''
    return registration, thunk


def literal_defaults(scan):
    return {field['name']: field['literal_initializer'] for field in scan['properties']
            if field.get('literal_initializer') is not None}


def generate_default_update(name, defaults):
    if not defaults:
        return '', '    if (NumChangedFields != 0)\n    {\n        return false;\n    }\n', ''
    factory = f'Z_Construct_UClass_{name}'
    rows = '\n'.join(f'            {{&{factory}_Statics::{field}, {value}}},' for field, value in defaults.items())
    helper = '''struct FManagedDefaultValue
{
    const FIntPropertyParams* Definition;
    int32 Value;
};

struct FManagedDefaultUpdate
{
    const FIntProperty* Property;
    int32 Value;
    TArray<UObject*> Targets;
};

bool IsReadyForDefaultUpdate(const UObject* Object)
{
    return IsValid(Object) && !Object->HasAnyFlags(RF_NeedLoad | RF_NeedPostLoad | RF_NeedPostLoadSubobjects
        | RF_BeginDestroyed | RF_FinishDestroyed);
}

bool PlanDefaultUpdates(UClass& Owner, TConstArrayView<FName> Fields, TConstArrayView<FManagedDefaultValue> Defaults,
    TArray<FManagedDefaultUpdate>& Updates, TArray<UClass*>& Constructors)
{
    if (Fields.Num() > Defaults.Num() || GIsTransacting || UE::IsSavingPackage() || IsLoading() || IsAsyncLoading())
    {
        return false;
    }
    UObject* CDO = Owner.GetDefaultObject(false);
    if (!IsReadyForDefaultUpdate(CDO) || !Owner.ClassConstructor)
    {
        return false;
    }

    TArray<UClass*> DerivedClasses;
    GetDerivedClasses(&Owner, DerivedClasses);
    for (UClass* Derived : DerivedClasses)
    {
        if (Derived->HasAnyClassFlags(CLASS_NewerVersionExists))
        {
            continue;
        }
        // A compiled native descendant may have captured the previous base constructor directly.
        if (!IsReadyForDefaultUpdate(Derived) || Derived->HasAnyClassFlags(CLASS_Native)
            || (Derived->ClassConstructor && Derived->ClassConstructor != Owner.ClassConstructor))
        {
            return false;
        }
        if (Derived->ClassConstructor)
        {
            Constructors.Add(Derived);
        }
    }
    Constructors.Add(&Owner);

    for (const FName Field : Fields)
    {
        const FManagedDefaultValue* Default = Defaults.FindByPredicate([Field](const FManagedDefaultValue& Entry)
        {
            return FName(UTF8_TO_TCHAR(Entry.Definition->NameUTF8)) == Field;
        });
        if (!Default)
        {
            return false;
        }
        const FIntProperty* Property = FindFProperty<FIntProperty>(&Owner, Field, EFieldIterationFlags::None);
        if (!Property || Updates.ContainsByPredicate([Property](const FManagedDefaultUpdate& Update)
        {
            return Update.Property == Property;
        }))
        {
            return false;
        }

        FManagedDefaultUpdate& Update = Updates.AddDefaulted_GetRef();
        Update.Property = Property;
        Update.Value = Default->Value;
        if (Property->GetPropertyValue_InContainer(CDO) == Default->Value)
        {
            continue;
        }
        // Use the old values along the entire archetype chain before changing any target.
        if (!PropertyAccessUtil::GetArchetypeInstancesInheritingPropertyValue(Property, CDO, Update.Targets))
        {
            return false;
        }
        Update.Targets.RemoveAll([](const UObject* Target)
        {
            return Target->GetClass()->HasAnyClassFlags(CLASS_NewerVersionExists);
        });
        for (const UObject* Target : Update.Targets)
        {
            if (!IsReadyForDefaultUpdate(Target))
            {
                return false;
            }
        }
        Update.Targets.Add(CDO);
    }
    return true;
}
'''
    prepare = f'''    TArray<FManagedDefaultUpdate> DefaultUpdates;
    TArray<UClass*> Constructors;
    if (NumChangedFields != 0)
    {{
        static const FManagedDefaultValue Defaults[] = {{
{rows}
        }};
        if (!PlanDefaultUpdates(*Existing, MakeArrayView(ChangedFields, NumChangedFields), MakeConstArrayView(Defaults),
            DefaultUpdates, Constructors))
        {{
            return false;
        }}
    }}
'''
    publish = f'''    for (const FManagedDefaultUpdate& Update : DefaultUpdates)
    {{
        for (UObject* Target : Update.Targets)
        {{
            Update.Property->SetPropertyValue_InContainer(Target, Update.Value);
        }}
    }}
    for (UClass* Class : Constructors)
    {{
        Class->ClassConstructor = &InternalConstructor<{name}>;
    }}
'''
    return helper, prepare, publish


def generate_managed_entry_points(scan, module, registration, class_registration, normalize_default_values,
                                  group_scope=''):
    name = scan['class_name']
    factory = f'Z_Construct_UClass_{name}'
    path = f'/Script/{module}.{name[1:]}'
    field_checks = '\n'.join(f'''    if (!MatchesProperty<F{PROPERTY_KINDS[field['type']]}Property>(*Existing, {factory}_Statics::{field['name']}, FieldFlags))
    {{
        return false;
    }}''' for field in scan['properties'])
    method_checks, apply_updates = [], []
    for method in scan['functions']:
        key = method['name']
        params = [f'&{key}_{param["name"]}' for param in method['parameters']]
        params.append(f'&{key}_ReturnValue')
        update = f'FManagedFunctionUpdate Update{key};'
        if group_scope:
            update = f'FManagedFunctionUpdate& Update{key} = Plan.Functions.AddDefaulted_GetRef();'
        method_checks.append(f'''    const FIntPropertyParams* const Expected{key}[] = {{{', '.join(params)}}};
    {update}
    if (!FindFunctionUpdate(*Existing, FName(TEXT("{key}")), {function_flags(method)},
        sizeof(F{key}Parameters), MakeConstArrayView(Expected{key}), &{name}::exec{key}, Update{key}))
    {{
        return false;
    }}''')
        apply_updates.append(f'''    Update{key}.Lookup->Pointer = Update{key}.Replacement;
    Update{key}.Function->SetNativeFunc(Update{key}.Replacement);''')

    property_helper = '''template <typename PropertyType>
bool MatchesProperty(const UStruct& Owner, const FGenericPropertyParams& Expected, EPropertyFlags Mask)
{
    const PropertyType* Property = FindFProperty<PropertyType>(&Owner, FName(UTF8_TO_TCHAR(Expected.NameUTF8)));
    return Property && Property->GetOwnerStruct() == &Owner && Property->ArrayDim == Expected.ArrayDim
        && Property->GetOffset_ForInternal() == Expected.Offset
        && (Property->GetPropertyFlags() & Mask) == Expected.PropertyFlags;
}
''' if scan['properties'] or scan['functions'] else ''
    function_helper = '''struct FManagedFunctionUpdate
{
    UFunction* Function;
    FNativeFunctionLookup* Lookup;
    FNativeFuncPtr Replacement;
};

bool FindFunctionUpdate(UClass& Owner, FName Name, EFunctionFlags Flags, uint16 FrameSize,
    TConstArrayView<const FIntPropertyParams*> Parameters, FNativeFuncPtr Replacement, FManagedFunctionUpdate& Update)
{
    UFunction* Function = Owner.FindFunctionByName(Name, EIncludeSuperFlag::ExcludeSuper);
    if (!Function || Function->GetOuterUClass() != &Owner || Function->FunctionFlags != Flags
        || Function->NumParms != Parameters.Num() || Function->ParmsSize != FrameSize)
    {
        return false;
    }
    for (const FIntPropertyParams* Parameter : Parameters)
    {
        if (!MatchesProperty<FIntProperty>(*Function, *Parameter, CPF_ParmFlags))
        {
            return false;
        }
    }
    FNativeFunctionLookup* Lookup = Owner.NativeFunctionLookupTable.FindByPredicate(
        [Name](const FNativeFunctionLookup& Entry) { return Entry.Name == Name; });
    if (!Lookup || !Lookup->Pointer || Lookup->Pointer != Function->GetNativeFunc())
    {
        return false;
    }
    Update = {Function, Lookup, Replacement};
    return true;
}
''' if method_checks else ''
    field_flags = '''    constexpr EPropertyFlags FieldFlags = CPF_NativeAccessSpecifiers | CPF_Edit
        | CPF_BlueprintVisible | CPF_BlueprintReadOnly;
''' if field_checks else ''
    validate = f'''    const UClass* Super = ResolveTypedScriptSuper();
    if (!Super
        || (ClassRegistration.InnerSingleton && ClassRegistration.InnerSingleton != Existing)
        || (ClassRegistration.OuterSingleton && ClassRegistration.OuterSingleton != Existing)
        || Existing->GetPathName() != TEXT("{path}")
        || Existing->GetSuperClass() != Super
        || !Existing->HasAllClassFlags(CLASS_Native | CLASS_Constructed)
        || Existing->GetPropertiesSize() != static_cast<int32>(DataSizeOf<{name}>())
        || Existing->GetStructureSize() != static_cast<int32>(sizeof({name}))
        || Existing->GetMinAlignment() != static_cast<int32>(alignof({name})))
    {{
        return false;
    }}

    int32 NumFields = 0;
    for (TFieldIterator<FProperty> Field(Existing, EFieldIterationFlags::None); Field; ++Field)
    {{
        ++NumFields;
    }}
    if (NumFields != {len(scan['properties'])} || Existing->NativeFunctionLookupTable.Num() != {len(scan['functions'])})
    {{
        return false;
    }}
{field_flags}{field_checks}
{chr(10).join(method_checks)}'''
    if group_scope:
        return generate_managed_group_member(group_scope, class_registration, property_helper,
                                             function_helper, validate, scan['functions'])

    defaults = literal_defaults(scan)
    if normalize_default_values:
        defaults = dict.fromkeys(defaults, 0)
    default_helper, plan_defaults, publish_defaults = generate_default_update(name, defaults)
    structural_fields = scan['fields'] if scan['additive_base_header_sha256'] else []
    reinstance_check, reinstance = '    return false;', '    return nullptr;'
    if structural_fields:
        checks = ',\n        '.join(f'&{factory}_Statics::{field["name"]}' for field in structural_fields)
        reinstance_check = f'''    if (!IsInGameThread() || IsGarbageCollecting() || bAllowClassConstruction || !Existing)
    {{
        return false;
    }}
    const UClass* Super = ResolveTypedScriptSuper();
    if (!Super
        || ClassRegistration.InnerSingleton || ClassRegistration.OuterSingleton || PackageRegistration.OuterSingleton
        || Existing->GetPathName() != TEXT("{path}") || Existing->GetSuperClass() != Super
        || !Existing->HasAllClassFlags(CLASS_Native | CLASS_Constructed)
        || Existing->HasAnyClassFlags(CLASS_NewerVersionExists | CLASS_CompiledFromBlueprint)
        || Existing->GetPropertiesSize() > static_cast<int32>(DataSizeOf<{name}>())
        || Existing->GetStructureSize() > static_cast<int32>(sizeof({name}))
        || Existing->GetMinAlignment() != static_cast<int32>(alignof({name})))
    {{
        return false;
    }}

    const FIntPropertyParams* const Expected[] = {{
        {checks}
    }};
    const int32 NumExpected = UE_ARRAY_COUNT(Expected);
    int32 OldFields = 0;
    for (TFieldIterator<FProperty> Field(Existing, EFieldIterationFlags::None); Field; ++Field)
    {{
        ++OldFields;
    }}
    if (OldFields >= NumExpected || Existing->NativeFunctionLookupTable.Num() != {len(scan['functions'])})
    {{
        return false;
    }}
    constexpr EPropertyFlags FieldFlags = CPF_NativeAccessSpecifiers | CPF_Edit
        | CPF_BlueprintVisible | CPF_BlueprintReadOnly;
    for (int32 Index = 0; Index < NumExpected; ++Index)
    {{
        const FIntPropertyParams& Field = *Expected[Index];
        if (Index < OldFields ? !MatchesProperty<FIntProperty>(*Existing, Field, FieldFlags)
            : FindFProperty<FProperty>(Existing, FName(UTF8_TO_TCHAR(Field.NameUTF8))) != nullptr)
        {{
            return false;
        }}
    }}
{chr(10).join(method_checks)}
    return true;'''
        reinstance = f'''    if (!UEClingCanReinstanceTypedScript(Existing))
    {{
        return nullptr;
    }}
    const IReload* Reload = GetActiveReloadInterface();
    if (!Reload || Reload->GetType() != EActiveReloadType::Reinstancing)
    {{
        return nullptr;
    }}

    // Keep the same script package. Stock reload owns the class name and old-to-new mapping.
    PackageRegistration.OuterSingleton = Existing->GetOutermost();
    bAllowClassConstruction = true;
{class_registration}
    ProcessNewlyLoadedUObjects(FName(TEXT("{module}")));
    bAllowClassConstruction = false;
    UClass* Replacement = ClassRegistration.OuterSingleton;
    return Replacement != Existing ? Replacement : nullptr;'''
    return f'''namespace
{{
{property_helper}
{function_helper}
{default_helper}
}}

extern "C" __declspec(dllexport) UClass* UEClingInstallTypedScript()
{{
    if (!IsInGameThread() || IsGarbageCollecting() || bAllowClassConstruction || !ResolveTypedScriptSuper())
    {{
        return nullptr;
    }}
    if (ClassRegistration.OuterSingleton)
    {{
        return ClassRegistration.OuterSingleton;
    }}
    if (FindPackage(nullptr, TEXT("/Script/{module}")))
    {{
        return nullptr;
    }}

    // The DLL may be loaded only to validate a replacement. Register only on cold install.
    bAllowClassConstruction = true;
{registration}
    ProcessNewlyLoadedUObjects(FName(TEXT("{module}")));
    bAllowClassConstruction = false;
    return ClassRegistration.OuterSingleton;
}}

static bool ApplyTypedScript(UClass* Existing, const FName* ChangedFields, int32 NumChangedFields)
{{
    if (!IsInGameThread() || IsGarbageCollecting() || bAllowClassConstruction || !Existing
        || NumChangedFields < 0 || (NumChangedFields != 0 && !ChangedFields))
    {{
        return false;
    }}
{validate}
{plan_defaults}

    // The installed class, reflected functions, default object and existing vtables keep their identities.
    PackageRegistration.OuterSingleton = Existing->GetOutermost();
    ClassRegistration.InnerSingleton = Existing;
    ClassRegistration.OuterSingleton = Existing;
{chr(10).join(apply_updates)}
{publish_defaults}    return true;
}}

extern "C" __declspec(dllexport) bool UEClingApplyTypedScript(UClass* Existing)
{{
    return ApplyTypedScript(Existing, nullptr, 0);
}}

extern "C" __declspec(dllexport) bool UEClingApplyTypedScriptWithDefaults(UClass* Existing,
    const FName* ChangedFields, int32 NumChangedFields)
{{
    return NumChangedFields > 0 && ApplyTypedScript(Existing, ChangedFields, NumChangedFields);
}}

extern "C" __declspec(dllexport) bool UEClingCanReinstanceTypedScript(UClass* Existing)
{{
{reinstance_check}
}}

extern "C" __declspec(dllexport) UClass* UEClingReinstanceTypedScript(UClass* Existing)
{{
{reinstance}
}}
'''


def generate_managed_group_member(scope, registration, property_helper, function_helper, validate, functions):
    function_plan = '    TArray<FManagedFunctionUpdate> Functions;\n' if functions else ''
    apply_functions = '''    for (const FManagedFunctionUpdate& Update : Plan.Functions)
    {
        Update.Lookup->Pointer = Update.Replacement;
        Update.Function->SetNativeFunc(Update.Replacement);
    }
''' if functions else ''
    return f'''namespace
{{
namespace {scope}
{{
{property_helper}
{function_helper}
struct FClassUpdate
{{
    UClass* Class = nullptr;
{function_plan}}};

void RegisterTypedClass()
{{
{registration}
}}

bool PrepareClassUpdate(UClass* Existing, FClassUpdate& Plan)
{{
    if (!Existing || Existing->HasAnyClassFlags(CLASS_NewerVersionExists | CLASS_CompiledFromBlueprint))
    {{
        return false;
    }}
{validate}
    Plan.Class = Existing;
    return true;
}}

void ApplyClassUpdate(const FClassUpdate& Plan)
{{
    ClassRegistration.InnerSingleton = Plan.Class;
    ClassRegistration.OuterSingleton = Plan.Class;
{apply_functions}}}
}}
}}
'''


def class_scope(name):
    return f'UEClingTyped_{name}'


def cpp_prelude(path, managed_load, include_defaults, include_object_dependency):
    managed_include = '#include "UObject/GarbageCollection.h"\n#include "UObject/Reload.h"\n' if managed_load else ''
    if managed_load and include_defaults:
        managed_include += '#include "CoreGlobals.h"\n#include "UObject/PropertyAccessUtil.h"\n#include "UObject/UObjectHash.h"\n'
    object_dependency = 'COREUOBJECT_API UClass* Z_Construct_UClass_UObject(ETypeConstructPhase Phase);' if include_object_dependency else ''
    return f'''#include "UObject/GeneratedCppIncludes.h"
{managed_include}#include {quoted(path.as_posix() if managed_load else path.name)}

PRAGMA_DISABLE_DEPRECATION_WARNINGS

static_assert(!UE_WITH_CONSTINIT_UOBJECT);

{object_dependency}

using namespace UECodeGen_Private;
'''


def package_definitions(module, class_crc, managed_load):
    package = f'/Script/{module}'
    managed_state = 'bool bAllowClassConstruction = false;\n' if managed_load else ''
    return f'''FPackageRegistrationInfo PackageRegistration;
{managed_state}UPackage* ConstructScriptPackage(ETypeConstructPhase)
{{
    if (!PackageRegistration.OuterSingleton)
    {{
        static const FPackageParams Params = {{
            {quoted(package)}, nullptr, 0, PKG_CompiledIn, {checksum(package)}, {class_crc}, METADATA_PARAMS(0, nullptr)
        }};
        ConstructUPackage(PackageRegistration.OuterSingleton, Params);
    }}
    return PackageRegistration.OuterSingleton;
}}
'''


def generate_cpp(scan, module, managed_load=False, normalize_default_values=False, group_names=()):
    name, path = scan['class_name'], scan['path']
    base = scan['base_name']
    group_scope = class_scope(name) if group_names else ''
    local_base = base in group_names
    factory = f'Z_Construct_UClass_{name}'
    package = f'/Script/{module}'
    class_crc = checksum(path.read_text(encoding='utf-8-sig'))
    if managed_load:
        class_crc = f'0x{scan["compatibility_header_sha256"][:8]}u'
    package_crc = checksum(package)
    class_metadata = [(flag if flag != 'Blueprintable' else 'IsBlueprintBase', 'true') for flag in scan['flags']]
    class_meta, class_params = metadata('ClassMetadata', class_metadata)
    function_bodies, thunks = [], []
    native_entries, function_entries = [], []
    for method in scan['functions']:
        key = method['name']
        registration, thunk = generate_function(name, method)
        function_bodies.append(registration)
        thunks.append(thunk)
        native_entries.append(f'        {{ .NameUTF8 = UTF8TEXT({quoted(key)}), .Pointer = &{name}::exec{key} }},')
        function_entries.append(f'        {{&Construct{key}, {quoted(key)}}},')
    if native_entries:
        native = f'''    static constexpr UE::CodeGen::FClassNativeFunction Entries[] = {{
{chr(10).join(native_entries)}
    }};
    FNativeFunctionRegistrar::RegisterFunctions({name}::StaticClass(), MakeConstArrayView(Entries));'''
        functions = f'''    static constexpr FClassFunctionLinkInfo Functions[] = {{
{chr(10).join(function_entries)}
    }};'''
        function_pointer, function_count = 'Functions', 'UE_ARRAY_COUNT(Functions)'
    else:
        native, functions = '', ''
        function_pointer, function_count = 'nullptr', '0'

    property_declarations, property_definitions, property_entries = [], [], []
    for field in scan['properties']:
        key = field['name']
        kind = PROPERTY_KINDS[field['type']]
        flags = ['CPF_NativeAccessSpecifierPublic']
        if 'EditAnywhere' in field['flags']:
            flags.append('CPF_Edit')
        if {'BlueprintReadOnly', 'BlueprintReadWrite'}.intersection(field['flags']):
            flags.append('CPF_BlueprintVisible')
        if 'BlueprintReadOnly' in field['flags']:
            flags.append('CPF_BlueprintReadOnly')
        category = [('Category', field['category'])] if field['category'] is not None else []
        meta_name = f'{name}_{key}Metadata' if group_scope else f'{key}Metadata'
        meta, params = metadata(meta_name, category)
        property_declarations.append(f'    static const F{kind}PropertyParams {key};')
        property_definitions.append(f'''{meta}const F{kind}PropertyParams {factory}_Statics::{key} = {{
    {quoted(key)}, nullptr, {' | '.join(flags)}, EPropertyGenFlags::{kind}, nullptr, nullptr,
    1, STRUCT_OFFSET({name}, {key}), {params}
}};''')
        property_entries.append(f'        reinterpret_cast<const FPropertyParamsBase*>(&{factory}_Statics::{key}),')
    if property_entries:
        properties = f'''    static const FPropertyParamsBase* const Properties[] = {{
{chr(10).join(property_entries)}
    }};'''
        property_pointer, property_count = 'Properties', 'UE_ARRAY_COUNT(Properties)'
    else:
        properties = ''
        property_pointer, property_count = 'nullptr', '0'

    class_registration = f'''static FRegisterCompiledInInfo RegisterClass({factory}, {name}::StaticPackage(), TEXT("{name}"), ClassRegistration,
    CONSTRUCT_RELOAD_VERSION_INFO(FClassReloadVersionInfo, sizeof({name}), {class_crc}));'''
    registration = f'''static FRegisterCompiledInInfo RegisterPackage(ConstructScriptPackage, {name}::StaticPackage(),
    PackageRegistration, CONSTRUCT_RELOAD_VERSION_INFO(FPackageReloadVersionInfo, {package_crc}, {class_crc}));
{class_registration}'''
    managed_guard = '''    if (!bAllowClassConstruction)
    {
        return Phase == ETypeConstructPhase::Inner ? ClassRegistration.InnerSingleton : ClassRegistration.OuterSingleton;
    }
''' if managed_load else ''
    if managed_load:
        local_registration = '\n'.join('    ' + line for line in registration.splitlines())
        local_class = '\n'.join('    ' + line for line in class_registration.splitlines())
        registration = generate_managed_entry_points(scan, module, local_registration, local_class,
                                                     normalize_default_values, group_scope).rstrip()
    elif group_scope:
        registration = f'namespace {{ namespace {group_scope} {{\n{class_registration}\n}} }}'

    if local_base:
        base_lookup = (f'FindObject<UClass>(FindPackage(nullptr, {name}::StaticPackage()), '
                       f'TEXT("{base[1:]}"))')
    else:
        base_lookup = f'{base}::StaticClass()'
    native_super = f'''UClass* ResolveTypedScriptSuper()
{{
    UClass* Super = {base_lookup};
    return Super && Super->HasAllClassFlags(CLASS_Native | CLASS_Constructed)
        && !Super->HasAnyClassFlags(CLASS_CompiledFromBlueprint | CLASS_NewerVersionExists) ? Super : nullptr;
}}
''' if managed_load or (base != 'UObject' and not local_base) else ''
    if base == 'UObject':
        super_dependency = '(FTypeConstructFunc*)Z_Construct_UClass_UObject'
    elif local_base:
        super_dependency = f'(FTypeConstructFunc*)Z_Construct_UClass_{base}'
    else:
        super_dependency = 'GetNativeSuperDependency'
        native_super += '''UObject* GetNativeSuperDependency(ETypeConstructPhase)
{
    return ResolveTypedScriptSuper();
}
'''

    scope_open = f'namespace {group_scope}\n{{\n' if group_scope else ''
    scope_close = '}\n' if group_scope else ''
    scope_using = f'    using namespace {group_scope};\n' if group_scope else ''
    package_code = '' if group_scope else package_definitions(module, class_crc, managed_load)
    scoped_meta, global_meta = (class_meta, '') if group_scope else ('', class_meta)
    body = f'''
namespace
{{
{scope_open}{package_code}FClassRegistrationInfo ClassRegistration;
{native_super}{scoped_meta}

{chr(10).join(function_bodies)}
void RegisterNativeFunctions()
{{
{native}
}}
{scope_close}}}

{chr(10).join(thunks)}
struct {factory}_Statics
{{
{chr(10).join(property_declarations)}
}};

{global_meta}{chr(10).join(property_definitions)}

UClass* {factory}(ETypeConstructPhase Phase)
{{
{scope_using}{managed_guard}    using TClass = {name};
    if (Phase == ETypeConstructPhase::Inner)
    {{
        if (!ClassRegistration.InnerSingleton)
        {{
            GetPrivateStaticClassBody(TClass::StaticPackage(), TEXT("{name[1:]}"),
                ClassRegistration.InnerSingleton, RegisterNativeFunctions, DataSizeOf<TClass>(), alignof(TClass),
                TClass::StaticClassFlags, TClass::StaticClassCastFlags(), TClass::StaticConfigName(),
                InternalConstructor<TClass>, InternalVTableHelperCtorCaller<TClass>,
                UOBJECT_CPPCLASS_STATICFUNCTIONS_FORCLASS(TClass), &TClass::Super::StaticClass, &TClass::WithinClass::StaticClass);
        }}
        return ClassRegistration.InnerSingleton;
    }}

    if (!ClassRegistration.OuterSingleton)
    {{
        static constexpr FCppClassTypeInfoStatic CppClassInfo = {{TCppClassTypeTraits<TClass>::IsAbstract}};
        static FTypeConstructFunc* Dependencies[] = {{
            {super_dependency}, (FTypeConstructFunc*)ConstructScriptPackage,
        }};
    {functions}
    {properties}
        static const FClassParams Params = {{
            &{factory}, nullptr, &CppClassInfo, Dependencies, {function_pointer},
            {property_pointer}, nullptr, UE_ARRAY_COUNT(Dependencies), {function_count}, {property_count}, 0,
            CLASS_Native | CLASS_MatchedSerializers, {class_params}
        }};
        ConstructUClass(ClassRegistration.OuterSingleton, Params);
    }}
    return ClassRegistration.OuterSingleton;
}}

{name}::{name}(const FObjectInitializer& ObjectInitializer) : Super(ObjectInitializer) {{}}
DEFINE_VTABLE_PTR_HELPER_CTOR_NS(, {name});
{name}::~{name}() = default;

{registration}
'''
    if group_scope:
        return body
    prelude = cpp_prelude(path, managed_load, bool(literal_defaults(scan)), base == 'UObject')
    return f'{prelude}{body}\nPRAGMA_ENABLE_DEPRECATION_WARNINGS\n'


def managed_group_exports(scans, module, package_registration):
    primary = class_scope(scans[0]['class_name'])
    local_names = {scan['class_name'] for scan in scans}
    external_supers, registrations, installed_checks, plans, apply_updates = [], [], [], [], []
    for index, scan in enumerate(scans):
        name = scan['class_name']
        scope = class_scope(name)
        singleton = f'{scope}::ClassRegistration.OuterSingleton'
        if scan['base_name'] not in local_names:
            external_supers.append(f'{scope}::ResolveTypedScriptSuper()')
        registrations.append(f'    {scope}::RegisterTypedClass();')
        installed_checks.append(singleton)
        existing = 'Existing' if index == 0 else f'FindObject<UClass>(Package, TEXT("{name[1:]}"))'
        plans.append(f'''    {scope}::FClassUpdate Plan{index};
    if (!{scope}::PrepareClassUpdate({existing}, Plan{index}))
    {{
        return false;
    }}''')
        apply_updates.append(f'    {scope}::ApplyClassUpdate(Plan{index});')
    required_supers = ' && '.join(external_supers)
    installed = ' && '.join(installed_checks)
    return f'''
extern "C" __declspec(dllexport) UClass* UEClingInstallTypedScript()
{{
    if (!IsInGameThread() || IsGarbageCollecting() || bAllowClassConstruction)
    {{
        return nullptr;
    }}
    if ({primary}::ClassRegistration.OuterSingleton)
    {{
        return {installed} ? {primary}::ClassRegistration.OuterSingleton : nullptr;
    }}
    if (FindPackage(nullptr, TEXT("/Script/{module}")) || !({required_supers}))
    {{
        return nullptr;
    }}

    bAllowClassConstruction = true;
    {package_registration}
{chr(10).join(registrations)}
    ProcessNewlyLoadedUObjects(FName(TEXT("{module}")));
    bAllowClassConstruction = false;
    return {installed} ? {primary}::ClassRegistration.OuterSingleton : nullptr;
}}

extern "C" __declspec(dllexport) bool UEClingApplyTypedScript(UClass* Existing)
{{
    if (!IsInGameThread() || IsGarbageCollecting() || bAllowClassConstruction || !Existing)
    {{
        return false;
    }}
    UPackage* Package = Existing->GetOutermost();
    if (PackageRegistration.OuterSingleton && PackageRegistration.OuterSingleton != Package)
    {{
        return false;
    }}
{chr(10).join(plans)}

    PackageRegistration.OuterSingleton = Package;
{chr(10).join(apply_updates)}
    return true;
}}

extern "C" __declspec(dllexport) bool UEClingApplyTypedScriptWithDefaults(UClass*, const FName*, int32)
{{
    return false;
}}

extern "C" __declspec(dllexport) bool UEClingCanReinstanceTypedScript(UClass*)
{{
    return false;
}}

extern "C" __declspec(dllexport) UClass* UEClingReinstanceTypedScript(UClass*)
{{
    return nullptr;
}}
'''


def generate_module_cpp(scans, module, managed_load=False, normalize_default_values=False):
    code = _module_cpp(scans, module, managed_load, normalize_default_values)
    return PropertyReload.package_source(code, module, "PackageRegistration") if managed_load else code


def _module_cpp(scans, module, managed_load, normalize_default_values):
    primary = scans[0]
    if len(scans) == 1:
        source = generate_cpp(primary, module, managed_load, normalize_default_values)
        if managed_load:
            source += PropertyReload.exports(primary['class_name'], module)
        return source

    class_names = tuple(scan['class_name'] for scan in scans)
    name = primary['class_name']
    prelude = cpp_prelude(primary['path'], managed_load, False, any(scan['base_name'] == 'UObject' for scan in scans))
    header_crc = checksum(primary['path'].read_text(encoding='utf-8-sig'))
    package_crc = checksum(f'/Script/{module}')
    package = package_definitions(module, header_crc, managed_load)
    registration = f'''static FRegisterCompiledInInfo RegisterPackage(ConstructScriptPackage, {name}::StaticPackage(),
        PackageRegistration, CONSTRUCT_RELOAD_VERSION_INFO(FPackageReloadVersionInfo, {package_crc}, {header_crc}));'''
    members = ''.join(generate_cpp(scan, module, managed_load, normalize_default_values, class_names) for scan in scans)
    exports = managed_group_exports(scans, module, registration) if managed_load else ''
    if managed_load:
        registration = ''
    return f'''{prelude}
namespace
{{
{package}{registration}
}}
{members}{exports}
PRAGMA_ENABLE_DEPRECATION_WARNINGS
'''


def quote_response(value):
    return '"' + value.replace('\\', '\\\\').replace('"', '\\"') + '"'


def replace_if_changed(path, contents):
    data = contents.encode('utf-8')
    if path.is_file() and path.read_bytes() == data:
        return
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as output:
        output.write(data)
        temporary = Path(output.name)
    try:
        temporary.replace(path)
    finally:
        temporary.unlink(missing_ok=True)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--worker', type=Path, required=True)
    cli.add_argument('--arguments', type=Path, required=True, help='JSON array of common Clang driver flags')
    cli.add_argument('--header', type=Path, required=True)
    cli.add_argument('--module', required=True)
    cli.add_argument('--output', type=Path, required=True)
    cli.add_argument('--ast-output', type=Path, help='Save the actual Clang AST JSON for diagnostics')
    cli.add_argument('--typed-ast', action='store_true', help='Read all reflected records in one compiler invocation')
    cli.add_argument('--managed-load', action='store_true', help='Generate explicit cold-install and body-update DLL exports')
    cli.add_argument('--metadata-output', type=Path, help='Write typed declaration and compatibility metadata as JSON')
    args = cli.parse_args()

    if not re.fullmatch(r'[A-Za-z_][A-Za-z_0-9]*', args.module):
        raise ValueError('module must be a C++ identifier')
    scans = scan_header(args.header)
    for scan in scans:
        if not re.fullmatch(r'U[A-Z][A-Za-z_0-9]*', scan['class_name']):
            raise ValueError(f'{scan["path"]}:{scan["class_line"]}: script UObject name must start with U followed by an uppercase letter')

    flags = json.loads(args.arguments.read_text(encoding='utf-8-sig'))
    if not isinstance(flags, list) or not all(isinstance(flag, str) and '\n' not in flag for flag in flags):
        raise ValueError('arguments must be a JSON array of individual driver flags')

    header = scans[0]['path']
    generated = header.stem + '.generated.h'
    if (header.parent / generated).exists():
        raise ValueError('keep generated outputs in a separate include directory')

    output_parent = args.output.resolve().parent
    output_parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='UEClingTypedDiscovery-', dir=output_parent) as workspace:
        temporary = Path(workspace)
        (temporary / generated).write_text(generated_header(scans, args.module), encoding='utf-8')
        source = temporary / 'Discover.cpp'
        checks = '\n'.join(f'''static_assert(std::is_base_of_v<UObject, {base}> && std::is_same_v<{base}::ThisClass, {base}>,
    "the script superclass must declare its own native UObject reflection");'''
                           for base in dict.fromkeys(scan['base_name'] for scan in scans))
        source.write_text(f'#include {quoted(header.as_posix())}\n{checks}\n', encoding='utf-8')
        response = temporary / 'Discover.rsp'
        declarations, diagnostics = [], []
        groups = [scans] if args.typed_ast else [[scan] for scan in scans]
        for group in groups:
            invocation = ['clang', '-I', temporary.as_posix(), *flags, '-x', 'c++', '-fsyntax-only']
            if args.typed_ast:
                command = ['--typed-ast', str(response), *(scan['class_name'] for scan in group)]
            else:
                command = ['--compile-only', str(response)]
                invocation += ['-Xclang', '-ast-dump=json', '-Xclang', f'-ast-dump-filter={group[0]["class_name"]}']
            invocation.append(source.as_posix())
            # TypedAst.cpp calls LLVM's TokenizeWindowsCommandLine directly.
            # Driver-style escaping would double each backslash in explicit
            # PCM bindings, loading an indirect import under a second name.
            text = (subprocess.list2cmdline(invocation) if args.typed_ast
                    else '\n'.join(map(quote_response, invocation)))
            response.write_text(text, encoding='utf-8')
            result = subprocess.run([str(args.worker.resolve()), *command],
                                    capture_output=True, encoding='utf-8', errors='replace')
            sys.stderr.write(result.stderr)
            if args.ast_output:
                diagnostics.append(result.stdout)
            if result.returncode:
                if args.ast_output:
                    args.ast_output.write_text('\n'.join(diagnostics), encoding='utf-8')
                raise ValueError(f'Clang AST discovery failed with exit code {result.returncode}')
            declarations.extend(read_ast(scan, result.stdout) for scan in group)
        if args.ast_output:
            args.ast_output.write_text('\n'.join(diagnostics), encoding='utf-8')

    args.output.mkdir(parents=True, exist_ok=True)
    replace_if_changed(args.output / generated, generated_header(declarations, args.module))
    replace_if_changed(args.output / (header.stem + '.generated.cpp'),
                       generate_module_cpp(declarations, args.module, args.managed_load))
    if args.metadata_output:
        normalized_glue = generate_module_cpp(declarations, args.module, args.managed_load, normalize_default_values=True)
        classes = [{'path': f'/Script/{args.module}.{item["class_name"][1:]}',
                    'source': {'path': str(header), 'line': item['class_line']}} for item in declarations]
        primary = declarations[0]
        if len(declarations) == 1:
            defaults = literal_defaults(primary)
            compatibility = primary['compatibility_header_sha256']
            additive = primary['additive_base_header_sha256']
            fields = primary['fields']
        else:
            defaults = {f'{item["path"]}.{field}': value for item, scan in zip(classes, declarations)
                        for field, value in literal_defaults(scan).items()}
            compatibility = hashlib.sha256(header.read_bytes()).hexdigest()
            additive, fields = '', []
        result = {
            'source': classes[0]['source'],
            'classes': classes,
            'defaults': defaults,
            'compatibility_header_sha256': compatibility,
            'additive_base_header_sha256': additive,
            'fields': fields,
            'glue_abi_sha256': hashlib.sha256(normalized_glue.encode('utf-8')).hexdigest(),
        }
        args.metadata_output.parent.mkdir(parents=True, exist_ok=True)
        replace_if_changed(args.metadata_output, json.dumps(result, ensure_ascii=False, indent=2) + '\n')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f'Typed reflection generation failed: {error}')
