// Included after the two generated translation units have been joined.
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

template <class T>
bool CheckClass(UClass* Class, UClass* Super, const FClassRegistrationInfo& Info,
                TConstArrayView<UE::CodeGen::FClassNativeFunction> Functions,
                TArray<FReplacement>& Plan)
{
    if (!Class || !Super || Class->GetSuperClass() != Super
        || !Class->HasAllClassFlags(CLASS_Constructed | CLASS_Native)
        || Class->HasAnyClassFlags(CLASS_NewerVersionExists | CLASS_CompiledFromBlueprint)
        || Class->GetPropertiesSize() != int32(DataSizeOf<T>())
        || Class->GetStructureSize() != int32(sizeof(T)) || Class->GetMinAlignment() != int32(alignof(T))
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

// Only after a structural install. New instances of an unchanged sibling
// must use constructors compiled against the new StaticClass/StaticStruct
// bindings. Never rewrite vtables or destructors of existing objects.
template <class T>
void AdoptConstructor(FClassRegistrationInfo& Info)
{
    Info.OuterSingleton->ClassConstructor = InternalConstructor<T>;
    Info.OuterSingleton->ClassVTableHelperCtorCaller = InternalVTableHelperCtorCaller<T>;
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
