#include "ClingScriptReflectionFunction.h"

#include "Blueprint/BlueprintExceptionInfo.h"
#include "Misc/ScopeExit.h"
#include "Serialization/Archive.h"
#include "UObject/Class.h"
#include "UObject/Script.h"
#include "UObject/Stack.h"
#include "UObject/StructOnScope.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace ClingScriptReflection
{
namespace
{
using namespace UECling::ScriptCache;
using EFunctionFlag = EReflectedFunctionFlags;
using EPropertyFlag = EReflectedPropertyFlags;

template <typename T>
constexpr uint32 Flag(T Value)
{
    return static_cast<uint32>(Value);
}

constexpr uint32 KnownFunctionFlags = Flag(EFunctionFlag::Callable) | Flag(EFunctionFlag::Pure)
    | Flag(EFunctionFlag::Event) | Flag(EFunctionFlag::Static) | Flag(EFunctionFlag::Override);

bool ValidateFunction(const FReflectedFunctionDescriptor& Descriptor, bool bInterface, FResolveType ResolveType,
    TArray<FName, TInlineAllocator<8>>& ParameterNames, FString& Error)
{
    if ((Descriptor.Flags & ~KnownFunctionFlags) || (bInterface ? Descriptor.Invoke != nullptr : !Descriptor.Invoke))
    {
        Error = TEXT("missing function handler or unknown function flags");
        return false;
    }
    if (bInterface && (!(Descriptor.Flags & Flag(EFunctionFlag::Event)) || (Descriptor.Flags & Flag(EFunctionFlag::Static))))
    {
        Error = TEXT("an interface function must declare a non-static Blueprint event");
        return false;
    }
    if (Descriptor.ParameterCount > MAX_uint8
        || (Descriptor.ParameterCount != 0 && Descriptor.Parameters == nullptr))
    {
        Error = TEXT("invalid function parameter array or count");
        return false;
    }
    if ((Descriptor.Flags & Flag(EFunctionFlag::Static))
        && (Descriptor.Flags & (Flag(EFunctionFlag::Event) | Flag(EFunctionFlag::Override))))
    {
        Error = TEXT("a static function cannot be a Blueprint event or override");
        return false;
    }

    const FName ReturnName(TEXT("ReturnValue"));
    TSet<FName> Seen;
    bool bHasOutput = false;
    for (uint32 Index = 0; Index < Descriptor.ParameterCount; ++Index)
    {
        const FReflectedPropertyDescriptor& Parameter = Descriptor.Parameters[Index];
        if (!(Parameter.Flags & Flag(EPropertyFlag::Parameter)))
        {
            Error = TEXT("function descriptor contains a member property");
            return false;
        }
        if (!ValidateProperty(Parameter, ResolveType, Error))
        {
            return false;
        }

        const FName ParameterName(UTF8_TO_TCHAR(Parameter.Name));
        const bool bReturn = (Parameter.Flags & Flag(EPropertyFlag::Return)) != 0;
        if (ParameterName.IsNone() || Seen.Contains(ParameterName))
        {
            Error = TEXT("function parameter names must be nonempty and unique");
            return false;
        }
        if (bReturn != (ParameterName == ReturnName) || (bReturn && Index + 1 != Descriptor.ParameterCount))
        {
            Error = TEXT("a return property must be named ReturnValue and be last");
            return false;
        }

        Seen.Add(ParameterName);
        ParameterNames.Add(ParameterName);
        bHasOutput |= bReturn || ((Parameter.Flags & Flag(EPropertyFlag::Out))
            && !(Parameter.Flags & (Flag(EPropertyFlag::Reference) | Flag(EPropertyFlag::Const))));
    }
    if ((Descriptor.Flags & Flag(EFunctionFlag::Pure)) && !bHasOutput)
    {
        Error = TEXT("a Blueprint pure function requires a return value or an output parameter");
        return false;
    }
    return true;
}

using FBaseFunctions = TArray<UFunction*, TInlineAllocator<4>>;

FBaseFunctions FindBaseFunctions(UClass& Owner, FName Name)
{
    FBaseFunctions Functions;
    if (UClass* Parent = Owner.GetSuperClass())
    {
        if (UFunction* Function = Parent->FindFunctionByName(Name))
        {
            Functions.Add(Function);
        }
    }
    for (UClass* Type = &Owner; Type != nullptr; Type = Type->GetSuperClass())
    {
        for (const FImplementedInterface& Interface : Type->Interfaces)
        {
            if (Interface.Class)
            {
                if (UFunction* Function = Interface.Class->FindFunctionByName(Name))
                {
                    Functions.AddUnique(Function);
                }
            }
        }
    }
    return Functions;
}

bool IsCompatibleOverride(const UFunction& Function, const UFunction& Base)
{
    if (Function.NumParms != Base.NumParms || !Function.IsSignatureCompatibleWith(&Base))
    {
        return false;
    }
    const FProperty* BaseParameter = CastField<FProperty>(Base.ChildProperties);
    for (const FProperty* Parameter = CastField<FProperty>(Function.ChildProperties);
        Parameter != nullptr; Parameter = CastField<FProperty>(Parameter->Next))
    {
        if (!BaseParameter || BaseParameter->GetFName() != Parameter->GetFName())
        {
            return false;
        }
        BaseParameter = CastField<FProperty>(BaseParameter->Next);
    }
    return true;
}

EFunctionFlags MakeFunctionFlags(uint32 Flags, const UFunction* Base)
{
    EFunctionFlags Result = FUNC_Native | FUNC_Public;
    if (Flags & (Flag(EFunctionFlag::Callable) | Flag(EFunctionFlag::Pure)))
    {
        Result |= FUNC_BlueprintCallable;
    }
    if (Flags & Flag(EFunctionFlag::Pure))
    {
        Result |= FUNC_BlueprintPure;
    }
    if (Flags & Flag(EFunctionFlag::Event))
    {
        Result |= FUNC_BlueprintEvent | FUNC_Event;
    }
    if (Flags & Flag(EFunctionFlag::Static))
    {
        Result |= FUNC_Static;
    }
    if (Base)
    {
        Result &= ~FUNC_AccessSpecifiers;
        Result |= Base->FunctionFlags & (FUNC_FuncInherit | FUNC_BlueprintPure | FUNC_AccessSpecifiers);
    }
    return Result;
}

bool UsesObjectPointerInVM(const FProperty& Property)
{
    // The VM marshals both strong and weak object properties as UObject*.
    // FClassProperty is also an FObjectProperty. Soft pointers retain their
    // own representation and therefore follow the ordinary property path.
    return Property.IsA<FObjectProperty>() || Property.IsA<FWeakObjectProperty>();
}

void* ReadCompiledArgument(FFrame& Stack, FProperty& Parameter, void* Scratch)
{
    FProperty* Source = CastField<FProperty>(Stack.PropertyChainForCompiledIn);
    if (!Source || !Source->SameType(&Parameter))
    {
        return nullptr;
    }
    Stack.PropertyChainForCompiledIn = Source->Next;

    if (Parameter.HasAnyPropertyFlags(CPF_OutParm))
    {
        // ProcessEvent makes a shallow argument frame copy and uses this
        // chain to point back into the original caller-owned parameter block.
        for (FOutParmRec* Out = Stack.OutParms; Out; Out = Out->NextOutParm)
        {
            if (Out->Property == Source)
            {
                return Out->PropAddr;
            }
        }
        return nullptr;
    }

    if (!Stack.Locals)
    {
        return nullptr;
    }
    Parameter.CopyCompleteValue(Scratch, Source->ContainerPtrToValuePtr<void>(Stack.Locals));
    return Scratch;
}

struct FBoolCopyBack
{
    const FBoolProperty* Property;
    void* Address;
    bool* Scratch;
    bool bWritable;
};

using FBoolCopyBacks = TArray<FBoolCopyBack, TInlineAllocator<2>>;

void* ReadBytecodeArgument(FFrame& Stack, FProperty& Parameter, void* Scratch, FBoolCopyBacks& BoolCopyBacks)
{
    if (Stack.bAbortingExecution || !Stack.Code || *Stack.Code == EX_EndFunctionParms)
    {
        return nullptr;
    }
    Stack.MostRecentProperty = nullptr;
    Stack.MostRecentPropertyAddress = nullptr;
    Stack.MostRecentPropertyContainer = nullptr;

    if (UsesObjectPointerInVM(Parameter))
    {
        UObject* Object = nullptr;
        Stack.Step(Stack.Object, &Object);
        Parameter.CopyCompleteValueFromScriptVM(Scratch, &Object);
    }
    else if (FBoolProperty* Bool = CastField<FBoolProperty>(&Parameter))
    {
        // Engine native bool thunks use a uint32 temporary for bytecode reads.
        uint32 Value = 0;
        Stack.Step(Stack.Object, &Value);
        Bool->SetPropertyValue(Scratch, Value != 0);
    }
    else
    {
        Stack.Step(Stack.Object, Scratch);
    }

    if (!Parameter.HasAnyPropertyFlags(CPF_OutParm) || !Stack.MostRecentPropertyAddress)
    {
        return Scratch;
    }

    FProperty* Source = Stack.MostRecentProperty;
    if (FArrayProperty* Array = CastField<FArrayProperty>(Source);
        Array && !Parameter.SameType(Source))
    {
        Source = Array->Inner;
    }
    void* Address = Stack.MostRecentPropertyAddress;
    if (const FBoolProperty* BoolSource = CastField<FBoolProperty>(Source);
        BoolSource && Parameter.IsA<FBoolProperty>() && !BoolSource->IsNativeBool())
    {
        // A packed Blueprint bool cannot be borrowed as a C++ bool&.
        // Reuse a scratch address when multiple arguments alias its bit.
        const bool bWritable = !Parameter.HasAnyPropertyFlags(CPF_ConstParm);
        for (FBoolCopyBack& Entry : BoolCopyBacks)
        {
            if (Entry.Address == Address && Entry.Property == BoolSource)
            {
                Entry.bWritable |= bWritable;
                return Entry.Scratch;
            }
        }

        bool* BoolValue = static_cast<bool*>(Scratch);
        *BoolValue = BoolSource->GetPropertyValue(Address);
        BoolCopyBacks.Add({BoolSource, Address, BoolValue, bWritable});
        return Scratch;
    }

    if (Source && Parameter.SameType(Source))
    {
        return Address;
    }

    // A const reference can bind to the converted temporary. A mutable
    // mismatched property cannot expose ABI-compatible native storage.
    return Parameter.HasAnyPropertyFlags(CPF_ConstParm) ? Scratch : nullptr;
}

void ReportBadInvocation(UObject* Context, UFunction& Function, FFrame& Stack)
{
    const FText Message = FText::FromString(FString::Printf(
        TEXT("Unable to marshal arguments to script function %s"), *Function.GetPathName()));
    if (Context)
    {
        const FBlueprintExceptionInfo Exception(EBlueprintExceptionType::NonFatalError, Message);
        FBlueprintCoreDelegates::ThrowScriptException(Context, Stack, Exception);
    }
    else
    {
        UE_LOG(LogTemp, Warning, TEXT("%s"), *Message.ToString());
    }
}
}

UFunction* CreateFunction(UClass* Owner, const UECling::ScriptCache::FReflectedFunctionDescriptor& Descriptor,
    FNativeFuncPtr HostThunk, FResolveType ResolveType, FString& Error)
{
    Error.Reset();
    if (!Owner || !HostThunk || !Descriptor.Name || !*Descriptor.Name)
    {
        Error = TEXT("function requires an owner, host thunk and name");
        return nullptr;
    }

    const FName Name(UTF8_TO_TCHAR(Descriptor.Name));
    if (Name.IsNone() || Owner->FindFunctionByName(Name, EIncludeSuperFlag::ExcludeSuper))
    {
        Error = TEXT("invalid or already declared function name");
        return nullptr;
    }
    TArray<FName, TInlineAllocator<8>> ParameterNames;
    const bool bInterface = Owner->HasAnyClassFlags(CLASS_Interface);
    if (!ValidateFunction(Descriptor, bInterface, ResolveType, ParameterNames, Error))
    {
        return nullptr;
    }

    const FBaseFunctions BaseFunctions = FindBaseFunctions(*Owner, Name);
    const bool bOverride = (Descriptor.Flags & Flag(EFunctionFlag::Override)) != 0;
    const bool bHasBaseFunction = !BaseFunctions.IsEmpty();
    if (bOverride != bHasBaseFunction)
    {
        Error = bOverride ? TEXT("override has no superclass or interface function")
            : TEXT("inherited function name requires Override");
        return nullptr;
    }
    for (const UFunction* Base : BaseFunctions)
    {
        if (!Base->HasAnyFunctionFlags(FUNC_BlueprintEvent)
            || Base->HasAnyFunctionFlags(FUNC_Final | FUNC_Static | FUNC_Private | FUNC_Net | FUNC_Delegate))
        {
            Error = TEXT("only overridable Blueprint events can be implemented by a script function");
            return nullptr;
        }
    }

    TStrongObjectPtr<UFunction> Candidate(NewObject<UFunction>(Owner, Name, RF_Public));
    UFunction* Function = Candidate.Get();
    bool bAttached = false;
    ON_SCOPE_EXIT
    {
        if (!bAttached)
        {
            Function->ClearFlags(RF_Public);
            Function->MarkAsGarbage();
        }
    };

    UFunction* Base = bHasBaseFunction ? BaseFunctions[0] : nullptr;
    Function->FunctionFlags = MakeFunctionFlags(Descriptor.Flags, Base);
    if (bInterface)
    {
        Function->FunctionFlags &= ~FUNC_Native;
    }
    Function->SetSuperStruct(Base);

    // Initialize each temporary field's element size before UFunction's
    // linker narrows the aggregate parameter layout to uint16 offsets.
    TArray<TUniquePtr<FProperty>, TInlineAllocator<8>> Parameters;
    FArchive LayoutArchive;
    uint64 ParameterEnd = 0;
    for (uint32 Index = 0; Index < Descriptor.ParameterCount; ++Index)
    {
        TUniquePtr<FProperty> Parameter(CreateProperty(Function, ParameterNames[Index],
            Descriptor.Parameters[Index], ResolveType, Error));
        if (!Parameter)
        {
            return nullptr;
        }
        Parameter->LinkWithoutChangingOffset(LayoutArchive);
        const int32 Alignment = Parameter->GetMinAlignment();
        const int32 Size = Parameter->GetSize();
        if (Alignment <= 0 || !FMath::IsPowerOfTwo(Alignment) || Size <= 0)
        {
            Error = TEXT("invalid function parameter size or alignment");
            return nullptr;
        }
        ParameterEnd = Align(ParameterEnd, static_cast<uint64>(Alignment))
            + Size;
        if (ParameterEnd > MAX_uint16)
        {
            Error = TEXT("function parameter layout exceeds UE's uint16 size");
            return nullptr;
        }
        if (Parameter->HasAnyPropertyFlags(CPF_OutParm))
        {
            Function->FunctionFlags |= FUNC_HasOutParms;
        }
        Parameters.Add(MoveTemp(Parameter));
    }
    for (int32 Index = Parameters.Num() - 1; Index >= 0; --Index)
    {
        Function->AddCppProperty(Parameters[Index].Release());
    }
    Function->StaticLink(true);
    if (Function->NumParms != Descriptor.ParameterCount || Function->ParmsSize != ParameterEnd)
    {
        Error = TEXT("linked UFunction layout does not match its descriptor");
        return nullptr;
    }
    for (const UFunction* BaseFunction : BaseFunctions)
    {
        if (!IsCompatibleOverride(*Function, *BaseFunction))
        {
            Error = FString::Printf(TEXT("incompatible signature for %s"), *BaseFunction->GetPathName());
            return nullptr;
        }
    }

    if (!bInterface)
    {
        Owner->AddNativeFunction(*Name.ToString(), HostThunk);
    }
    Function->Bind();
    Function->Next = Owner->Children;
    Owner->Children = Function;
    Owner->AddFunctionToFunctionMap(Function, Name);
    bAttached = true;
    return Function;
}

void InvokeFunction(UObject* Context, UFunction& Function, FFrame& Stack, void* Result,
    UECling::ScriptCache::FReflectedInvoke Invoke)
{
    FStructOnScope Scratch(&Function);
    uint8* Memory = Scratch.GetStructMemory();
    TArray<void*, TInlineAllocator<8>> Arguments;
    FBoolCopyBacks BoolCopyBacks;
    const bool bBytecode = Stack.Code != nullptr;
    bool bValid = true;

    FProperty* ReturnProperty = nullptr;
    for (FProperty* Parameter = CastField<FProperty>(Function.ChildProperties);
        Parameter && Parameter->HasAnyPropertyFlags(CPF_Parm);
        Parameter = CastField<FProperty>(Parameter->Next))
    {
        if (Parameter->HasAnyPropertyFlags(CPF_ReturnParm))
        {
            ReturnProperty = Parameter;
            break;
        }

        void* Storage = Parameter->ContainerPtrToValuePtr<void>(Memory);
        void* Argument = bBytecode
            ? ReadBytecodeArgument(Stack, *Parameter, Storage, BoolCopyBacks)
            : ReadCompiledArgument(Stack, *Parameter, Storage);
        bValid &= Argument != nullptr;
        Arguments.Add(Argument);
    }

    // P_FINISH consumes exactly the EX_EndFunctionParms marker for VM calls.
    // If stale bytecode supplied extra arguments, abort instead of treating
    // an arbitrary expression byte as that marker.
    if (bBytecode)
    {
        if (Stack.Code && *Stack.Code == EX_EndFunctionParms)
        {
            ++Stack.Code;
        }
        else
        {
            Stack.bAbortingExecution = true;
            bValid = false;
        }
    }
    if (!(bValid && !Stack.bAbortingExecution && Invoke))
    {
        ReportBadInvocation(Context, Function, Stack);
        return;
    }

    void* ReturnValue = ReturnProperty ? ReturnProperty->ContainerPtrToValuePtr<void>(Memory) : nullptr;
    const FReflectedCall Call{
        Function.HasAnyFunctionFlags(FUNC_Static) ? nullptr : Context,
        ReturnValue,
        static_cast<uint32>(Arguments.Num()),
        Arguments.GetData(),
    };
    Invoke(Call);

    for (const FBoolCopyBack& Entry : BoolCopyBacks)
    {
        if (Entry.bWritable)
        {
            Entry.Property->SetPropertyValue(Entry.Address, *Entry.Scratch);
        }
    }
    if (Result && ReturnProperty)
    {
        if (bBytecode)
        {
            ReturnProperty->CopyCompleteValueToScriptVM(Result, ReturnValue);
        }
        else
        {
            ReturnProperty->CopyCompleteValue(Result, ReturnValue);
        }
    }
}
}
