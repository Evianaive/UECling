// Shared with each registration unit. Only that unit needs the script class.
namespace UEClingNative
{
struct FClassBinding
{
    SIZE_T DataSize;
    SIZE_T Size;
    SIZE_T Alignment;
    UClass::ClassConstructorType Constructor;
    UClass::ClassVTableHelperCtorCallerType VTableHelper;
};

template <class T>
constexpr FClassBinding BindingFor()
{
    return {DataSizeOf<T>(), sizeof(T), alignof(T), InternalConstructor<T>, InternalVTableHelperCtorCaller<T>};
}
}
// UECLING_END_CLASS_BINDING
@CLASS_BINDINGS@

// UECling defers both automatic registrars until the host accepts a cold install.
// Body-only updates reuse reflection objects. A property edit has its own
// explicit class-only registration path scoped by the host FReload.
namespace UEClingNative
{
struct FReplacement
{
    UFunction* Function;
    FNativeFunctionLookup* Entry;
    FNativeFuncPtr Pointer;
};

bool CheckClass(const FClassBinding& Binding, UClass* Class, UClass* Super, const FClassRegistrationInfo& Info,
                TConstArrayView<UE::CodeGen::FClassNativeFunction> Functions,
                TArray<FReplacement>& Plan)
{
    if (!Class || !Super || Class->GetSuperClass() != Super
        || !Class->HasAllClassFlags(CLASS_Constructed | CLASS_Native)
        || Class->HasAnyClassFlags(CLASS_NewerVersionExists | CLASS_CompiledFromBlueprint)
        || Class->GetPropertiesSize() != int32(Binding.DataSize)
        || Class->GetStructureSize() != int32(Binding.Size) || Class->GetMinAlignment() != int32(Binding.Alignment)
        || (Info.InnerSingleton && Info.InnerSingleton != Class)
        || (Info.OuterSingleton && Info.OuterSingleton != Class)
        || Class->NativeFunctionLookupTable.Num() != Functions.Num())
    {
        return false;
    }
    for (const UE::CodeGen::FClassNativeFunction& Native : Functions)
    {
        const FName Name(UTF8_TO_TCHAR(Native.NameUTF8));
        UFunction* Function = Class->FindFunctionByName(Name, EIncludeSuperFlag::ExcludeSuper);
        FNativeFunctionLookup* Entry = Class->NativeFunctionLookupTable.FindByPredicate(
            [Name](const FNativeFunctionLookup& Candidate) { return Candidate.Name == Name; });
        if (!Function || Function->GetOuterUClass() != Class || !Function->HasAllFunctionFlags(FUNC_Native)
            || !Native.Pointer || !Entry || !Entry->Pointer || Function->GetNativeFunc() != Entry->Pointer)
        {
            return false;
        }
        Plan.Add(FReplacement{Function, Entry, Native.Pointer});
    }
    return true;
}

template <class T>
bool CheckClass(UClass* Class, UClass* Super, const FClassRegistrationInfo& Info,
                TConstArrayView<UE::CodeGen::FClassNativeFunction> Functions,
                TArray<FReplacement>& Plan)
{
    return CheckClass(BindingFor<T>(), Class, Super, Info, Functions, Plan);
}

// Only after a structural install. New instances of an unchanged sibling
// must use constructors compiled against the new StaticClass/StaticStruct
// bindings. Never rewrite vtables or destructors of existing objects.
void AdoptConstructor(const FClassBinding& Binding, FClassRegistrationInfo& Info)
{
    Info.OuterSingleton->ClassConstructor = Binding.Constructor;
    Info.OuterSingleton->ClassVTableHelperCtorCaller = Binding.VTableHelper;
}

template <class T>
void AdoptConstructor(FClassRegistrationInfo& Info)
{
    AdoptConstructor(BindingFor<T>(), Info);
}

template <class T, class V>
void Bind(TRegistrationInfo<T, V>& Info, T* Value)
{
    Info.InnerSingleton = Info.OuterSingleton = Value;
}
}

extern "C" __declspec(dllexport) UClass* UEClingInstallTypedScript()
{
    if (!IsInGameThread() || IsGarbageCollecting() || FindPackage(nullptr, TEXT("/Script/@MODULE@")))
    {
        return nullptr;
    }
    UEClingRegisterPackage();
    UEClingRegisterFile();
    ProcessNewlyLoadedUObjects(FName(TEXT("@MODULE@")));
    return @PRIMARY@.OuterSingleton;
}

// The host first compares the complete declaration, generator, generated glue,
// registration inputs and flags. Layout changes never use this function.
extern "C" __declspec(dllexport) bool UEClingApplyTypedScript(UClass* Existing)
{
    if (!IsInGameThread() || IsGarbageCollecting() || !Existing
        || Existing->GetPathName() != TEXT("/Script/@MODULE@.@NAME@"))
    {
        return false;
    }
    UPackage* Package = Existing->GetOutermost();
    if (@PACKAGE@.OuterSingleton && @PACKAGE@.OuterSingleton != Package)
    {
        return false;
    }
    TArray<UEClingNative::FReplacement> Plan;
@CHECKS@
    @PACKAGE@.OuterSingleton = Package;
@BINDINGS@
    for (const auto& Update : Plan)
    {
        Update.Entry->Pointer = Update.Pointer;
        Update.Function->SetNativeFunc(Update.Pointer);
    }
    return true;
}
