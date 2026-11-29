// Copyright ClingDev. All Rights Reserved.

#include "ClingScriptClass.h"

#include "CppInterOp/CppInterOp.h"
#include "ClingRuntime.h"
#include "Containers/StringConv.h"
#include "HAL/PlatformMath.h"
#include "Internationalization/Regex.h"
#include "UObject/Object.h"
#include "UObject/UnrealType.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"

DEFINE_LOG_CATEGORY_STATIC(LogClingScriptClass, Log, All);

// ============================================================================
// CppInterOp String Callback Helpers
// ============================================================================

namespace
{
/** Thread-local string capture for CppInterOp callbacks that take CppCallback<void(const char*)>. */
static thread_local FString GClingStringResult;

static void ClingStringCallback(const char* InString)
{
	GClingStringResult = UTF8_TO_TCHAR(InString);
}

static FString GetCppName(Cpp::TCppScope_t Scope)
{
	GClingStringResult.Empty();
	Cpp::GetName(Scope, &ClingStringCallback);
	return GClingStringResult;
}

static FString GetCppTypeString(Cpp::TCppType_t Type)
{
	GClingStringResult.Empty();
	Cpp::GetTypeAsString(Type, &ClingStringCallback);
	return GClingStringResult;
}
} // anonymous namespace

// ============================================================================
// Static Factory — Main Entry Point
// ============================================================================

UClingScriptClass* UClingScriptClass::CreateClass(
	UObject* Outer,
	const FString& ClassName,
	UClass* ParentClass,
	const FString& CppSourceCode)
{
	UE_LOG(LogClingScriptClass, Log, TEXT("=== UClingScriptClass::CreateClass ==="));
	UE_LOG(LogClingScriptClass, Log, TEXT("  ClassName: %s"), *ClassName);
	UE_LOG(LogClingScriptClass, Log, TEXT("  Parent:    %s"), *GetNameSafe(ParentClass));

	if (!Outer)
	{
		Outer = GetTransientPackage();
	}

	// -----------------------------------------------------------------------
	// Step 0: Handle recompilation — find and clean up old class
	// (Follows RigVM URigVMMemoryStorageGeneratorClass pattern)
	// -----------------------------------------------------------------------
	if (UObject* OldClassObject = StaticFindObjectFastInternal(
			UClingScriptClass::StaticClass(), Outer, *ClassName, EFindObjectFlags::ExactClass))
	{
		if (UClingScriptClass* OldClass = Cast<UClingScriptClass>(OldClassObject))
		{
			UE_LOG(LogClingScriptClass, Log, TEXT("  Recompiling — marking old class garbage"));
			OldClass->ClassFlags |= CLASS_NewerVersionExists;
			OldClass->Rename(
				*MakeUniqueObjectName(GetTransientPackage(), UClingScriptClass::StaticClass())
					.ToString(),
				GetTransientPackage(),
				REN_DontCreateRedirectors | REN_DoNotDirty | REN_ForceNoResetLoaders);
			OldClass->MarkAsGarbage();
		}
	}

	// -----------------------------------------------------------------------
	// Step 1: Allocate the UClass subclass
	// (Follows Optimus GetClassForType pattern)
	// -----------------------------------------------------------------------
	UClingScriptClass* NewClass = NewObject<UClingScriptClass>(
		Outer, *ClassName, RF_Public | RF_Standalone);
	if (!NewClass)
	{
		UE_LOG(LogClingScriptClass, Error, TEXT("  NewObject<UClingScriptClass> returned nullptr!"));
		return nullptr;
	}

	NewClass->SourceCode = CppSourceCode;
	NewClass->SourceCodeHash = GetTypeHash(CppSourceCode);

	// -----------------------------------------------------------------------
	// Step 2: Set up class hierarchy — parent, flags, property link
	// (Follows Optimus/RigVM pattern)
	// -----------------------------------------------------------------------
	NewClass->SetSuperStruct(ParentClass);
	NewClass->PropertyLink = ParentClass->PropertyLink;
	NewClass->ClassWithin = ParentClass->ClassWithin;
	NewClass->ClassConfigName = ParentClass->ClassConfigName;
	NewClass->ClassFlags |= CLASS_Hidden | CLASS_CompiledFromBlueprint;
	NewClass->ClassCastFlags |= ParentClass->ClassCastFlags;
	NewClass->ClassConstructor = &UClingScriptClass::StaticConstructor;

	// -----------------------------------------------------------------------
	// Step 2.5: Create a fresh CppInterOp interpreter for this class.
	// Each UClingScriptClass owns its interpreter to avoid ODR violations
	// (no class redefinition in the same translation unit) and to ensure
	// the JIT binary outlives the UClass.
	// -----------------------------------------------------------------------
	{
		NewClass->Interpreter = FClingRuntimeModule::Get().StartNewInterp();
		if (!NewClass->Interpreter.IsValid())
		{
			UE_LOG(LogClingScriptClass, Error, TEXT("  Failed to create interpreter!"));
			NewClass->ClearFlags(RF_Public | RF_Standalone);
			NewClass->MarkAsGarbage();
			return nullptr;
		}
		UE_LOG(LogClingScriptClass, Log, TEXT("  Created fresh interpreter for class"));
	}

	// -----------------------------------------------------------------------
	// Step 3: JIT-compile the C++ source code via CppInterOp
	// -----------------------------------------------------------------------
	Cpp::TCppScope_t ClassScope = NewClass->CompileSource(CppSourceCode);
	if (!ClassScope)
	{
		UE_LOG(LogClingScriptClass, Error, TEXT("  C++ class not found in compiled source"));
		NewClass->ClearFlags(RF_Public | RF_Standalone);
		NewClass->MarkAsGarbage();
		return nullptr;
	}

	NewClass->CppClassName = GetCppName(ClassScope);
	UE_LOG(LogClingScriptClass, Log, TEXT("  C++ class identified: %s"), *NewClass->CppClassName);

	// Check parent relationship
	if (Cpp::TCppScope_t CppParentScope = Cpp::GetBaseClass(ClassScope, 0))
	{
		NewClass->CppParentClassName = GetCppName(CppParentScope);
		UE_LOG(LogClingScriptClass, Log, TEXT("  C++ parent class: %s"), *NewClass->CppParentClassName);
	}

	// -----------------------------------------------------------------------
	// Step 4: Create UE properties from C++ datamembers
	// -----------------------------------------------------------------------
	if (!NewClass->AddPropertiesFromCpp(ClassScope))
	{
		UE_LOG(LogClingScriptClass, Warning, TEXT("  No C++ properties added (or failed)"));
	}

	// -----------------------------------------------------------------------
	// Step 4.5: Ensure PropertiesSize covers the full C++ class layout.
	// UE computes PropertiesSize from UProperty sizes, but the C++ class
	// may have non-UProperty members (e.g., private fields, types we don't
	// yet map). Use CppInterOp's SizeOf to get the real class size and
	// take the maximum.
	// -----------------------------------------------------------------------
	{
		const size_t CppClassSize = NewClass->Interpreter.SizeOf(ClassScope);
		if (CppClassSize > (size_t)NewClass->PropertiesSize)
		{
			UE_LOG(LogClingScriptClass, Log,
				TEXT("  PropertiesSize expanded: %d -> %zu (C++ class is larger)"),
				NewClass->PropertiesSize, CppClassSize);
			NewClass->PropertiesSize = (int32)CppClassSize;
		}
	}

	// -----------------------------------------------------------------------
	// Step 5: Create UE functions from C++ methods (TODO: implement)
	// -----------------------------------------------------------------------
	// NewClass->AddFunctionsFromCpp(ClassScope);

	// -----------------------------------------------------------------------
	// Step 6: Finalize the class
	// -----------------------------------------------------------------------
	NewClass->FinalizeClass();

	UE_LOG(LogClingScriptClass, Log, TEXT("  Class created successfully: %s"), *NewClass->GetPathName());
	UE_LOG(LogClingScriptClass, Log, TEXT("=== CreateClass complete ==="));
	return NewClass;
}

// ============================================================================
// C++ Source Compilation
// ============================================================================

Cpp::TCppScope_t UClingScriptClass::CompileSource(const FString& CppSourceCode)
{
	// JIT-compile using this class's dedicated interpreter (fresh, no ODR conflicts).
	if (Interpreter.Process(TCHAR_TO_UTF8(*CppSourceCode)) != 0)
	{
		UE_LOG(LogClingScriptClass, Error, TEXT("  Interpreter.Process() compilation failed!"));
		return nullptr;
	}

	// Find the class by name in the JIT-compiled scope
	FString ClassName = FindCppClassName(CppSourceCode);
	if (ClassName.IsEmpty())
	{
		UE_LOG(LogClingScriptClass, Error, TEXT("  Could not extract class name from source code"));
		return nullptr;
	}

	Cpp::TCppScope_t ClassScope = Interpreter.GetScope(TCHAR_TO_UTF8(*ClassName));
	if (!ClassScope)
	{
		// Try the global scope as a fallback
		ClassScope = Interpreter.GetScope(TCHAR_TO_UTF8(*ClassName), Interpreter.GetGlobalScope());
	}

	return ClassScope;
}

FString UClingScriptClass::FindCppClassName(const FString& CppSourceCode)
{
	// Regex: class/struct [identifier]
	FRegexPattern Pattern(TEXT("(?:class|struct)\\s+(?:[A-Za-z_]\\w*\\s+)*([A-Za-z_]\\w*)"));
	FRegexMatcher Matcher(Pattern, CppSourceCode);
	if (Matcher.FindNext())
	{
		return Matcher.GetCaptureGroup(1);
	}
	return FString();
}

// ============================================================================
// Property Creation from C++ Types
// ============================================================================

FProperty* UClingScriptClass::CreatePropertyFromCppType(
	Cpp::TCppScope_t VarScope,
	UObject* Outer,
	FName Name,
	int32 Offset)
{
	const FString TypeName = GetCppTypeString(Cpp::GetVariableType(VarScope));
	const FString PropertyName = Name.ToString();
	const FTCHARToUTF8 NameUtf8(*PropertyName);
	constexpr EPropertyFlags PropFlags =
		CPF_BlueprintVisible | CPF_Edit | CPF_ZeroConstructor;

	// Primitive types
	if (TypeName == TEXT("int") || TypeName == TEXT("int32_t"))
	{
		UECodeGen_Private::FIntPropertyParams Params = {
			NameUtf8.Get(), nullptr, PropFlags,
			UECodeGen_Private::EPropertyGenFlags::Int,
			nullptr, nullptr, 1, (uint16)Offset, METADATA_PARAMS(0, nullptr) };
		return new FIntProperty(Outer, Params);
	}
	if (TypeName == TEXT("float"))
	{
		UECodeGen_Private::FFloatPropertyParams Params = {
			NameUtf8.Get(), nullptr, PropFlags,
			UECodeGen_Private::EPropertyGenFlags::Float,
			nullptr, nullptr, 1, (uint16)Offset, METADATA_PARAMS(0, nullptr) };
		return new FFloatProperty(Outer, Params);
	}
	if (TypeName == TEXT("double"))
	{
		UECodeGen_Private::FDoublePropertyParams Params = {
			NameUtf8.Get(), nullptr, PropFlags,
			UECodeGen_Private::EPropertyGenFlags::Double,
			nullptr, nullptr, 1, (uint16)Offset, METADATA_PARAMS(0, nullptr) };
		return new FDoubleProperty(Outer, Params);
	}
	if (TypeName == TEXT("bool"))
	{
		// TODO: FBoolProperty requires a valid SetBitFunc for offset determination.
		// The UECodeGen_Private::FBoolPropertyParams SetBitFunc field is used
		// by DetermineBitfieldOffsetAndMask to compute the bool's byte offset
		// and bit mask within that byte. For now, we use FByteProperty as a
		// workaround (maps to uint8, 0=false, 1=true).
		UECodeGen_Private::FBytePropertyParams Params = {
			NameUtf8.Get(), nullptr, PropFlags,
			UECodeGen_Private::EPropertyGenFlags::Byte,
			nullptr, nullptr, 1, (uint16)Offset, nullptr,
			METADATA_PARAMS(0, nullptr) };
		return new FByteProperty(Outer, Params);
	}
	if (TypeName == TEXT("int64_t") || TypeName == TEXT("long long"))
	{
		UECodeGen_Private::FInt64PropertyParams Params = {
			NameUtf8.Get(), nullptr, PropFlags,
			UECodeGen_Private::EPropertyGenFlags::Int64,
			nullptr, nullptr, 1, (uint16)Offset, METADATA_PARAMS(0, nullptr) };
		return new FInt64Property(Outer, Params);
	}
	if (TypeName == TEXT("uint8_t") || TypeName == TEXT("unsigned char"))
	{
		UECodeGen_Private::FBytePropertyParams Params = {
			NameUtf8.Get(), nullptr, PropFlags,
			UECodeGen_Private::EPropertyGenFlags::Byte,
			nullptr, nullptr, 1, (uint16)Offset, nullptr,
			METADATA_PARAMS(0, nullptr) };
		return new FByteProperty(Outer, Params);
	}

	// FString
	if (TypeName == TEXT("FString"))
	{
		UECodeGen_Private::FStrPropertyParams Params = {
			NameUtf8.Get(), nullptr, PropFlags,
			UECodeGen_Private::EPropertyGenFlags::Str,
			nullptr, nullptr, 1, (uint16)Offset, METADATA_PARAMS(0, nullptr) };
		return new FStrProperty(Outer, Params);
	}

	// FName
	if (TypeName == TEXT("FName"))
	{
		UECodeGen_Private::FNamePropertyParams Params = {
			NameUtf8.Get(), nullptr, PropFlags,
			UECodeGen_Private::EPropertyGenFlags::Name,
			nullptr, nullptr, 1, (uint16)Offset, METADATA_PARAMS(0, nullptr) };
		return new FNameProperty(Outer, Params);
	}

	// FText
	if (TypeName == TEXT("FText"))
	{
		UECodeGen_Private::FTextPropertyParams Params = {
			NameUtf8.Get(), nullptr, PropFlags,
			UECodeGen_Private::EPropertyGenFlags::Text,
			nullptr, nullptr, 1, (uint16)Offset, METADATA_PARAMS(0, nullptr) };
		return new FTextProperty(Outer, Params);
	}

	UE_LOG(LogClingScriptClass, Warning,
		TEXT("  Unsupported C++ type '%s' for property '%s' — skipping"),
		*TypeName, *Name.ToString());
	return nullptr;
}

// ============================================================================
// Property Population from C++ Datamembers
// ============================================================================

bool UClingScriptClass::AddPropertiesFromCpp(Cpp::TCppScope_t ClassScope)
{
	struct FVarInfo
	{
		FString Name;
		Cpp::TCppScope_t Var;
	};

	TArray<FVarInfo> Vars;
	const TArray<FVarInfo>* GVarsPtr = &Vars;

	Interpreter.GetDatamembers(ClassScope,
		[GVarsPtr](const Cpp::TCppScope_t* VarScopes, size_t Size)
		{
			for (size_t i = 0; i < Size; ++i)
			{
				const FString VarName = GetCppName(VarScopes[i]);
				if (!VarName.IsEmpty())
				{
					const_cast<TArray<FVarInfo>*>(GVarsPtr)->Add({VarName, VarScopes[i]});
				}
			}
		});

	UE_LOG(LogClingScriptClass, Log, TEXT("  Found %d C++ data members"), Vars.Num());

	if (Vars.Num() == 0)
	{
		return false;
	}

	// Use FField::FLinkedListBuilder for clean property chain management
	// (Follows RigVM CreateStorageClass pattern)
	FField::FLinkedListBuilder PropertyListBuilder(&ChildProperties);

	for (const FVarInfo& Var : Vars)
	{
		// Skip static members, const members, and private members
		if (Cpp::IsStaticVariable(Var.Var))
		{
			UE_LOG(LogClingScriptClass, Verbose,
				TEXT("    Skipping static member: %s"), *Var.Name);
			continue;
		}

		if (Cpp::IsPrivateVariable(Var.Var))
		{
			UE_LOG(LogClingScriptClass, Verbose,
				TEXT("    Skipping private member: %s"), *Var.Name);
			continue;
		}

		// Get the Cling-level offset of the member within the complete C++ class.
		// Cpp::GetVariableOffset returns the full byte offset from the object base,
		// which already includes parent class layout. Use it directly as the
		// UE FProperty::Offset — no additional offset accumulation needed.
		const intptr_t ClingOffset = Interpreter.GetVariableOffset(Var.Var, ClassScope);
		const int32 PropOffset = (int32)ClingOffset;

		Cpp::TCppType_t VarType = Cpp::GetVariableType(Var.Var);
		const FString TypeName = GetCppTypeString(VarType);

		FProperty* NewProp = CreatePropertyFromCppType(Var.Var, this, *Var.Name, PropOffset);
		if (NewProp)
		{
			PropertyListBuilder += NewProp;
			UE_LOG(LogClingScriptClass, Log,
				TEXT("    + %s : %s (offset: %d)"), *Var.Name, *TypeName, PropOffset);
		}
	}

	return true;
}

// ============================================================================
// Function Creation from C++ Methods
// ============================================================================

bool UClingScriptClass::AddFunctionsFromCpp(Cpp::TCppScope_t ClassScope)
{
	// TODO: Implement function mirroring from C++ methods.
	// This involves:
	//   1. Cpp::GetClassMethods() to enumerate methods
	//   2. Skipping constructors, destructors, operators
	//   3. Creating UFunction with Cpp::GetFunctionNumArgs, GetFunctionArgType,
	//      GetFunctionReturnType for signature
	//   4. Generating a JIT-wrapper via Cpp::Process that calls the C++ method
	//   5. Cpp::GetFunctionAddress to get the wrapper address
	//   6. UFunction->SetNativeFunc(wrapper_address)
	//   7. AddFunctionToFunctionMap(Function, FunctionName)
	//
	// Reference: llvm20_clang-repl_blueprint branch,
	//            FClingScriptBlueprintCompiler::CreateFunctionList()
	return false;
}

// ============================================================================
// Finalize — Bind, Link, CDO
// ============================================================================

void UClingScriptClass::FinalizeClass()
{
	UE_LOG(LogClingScriptClass, Log, TEXT("  Finalizing class..."));

	// Step 1: Bind functions into lookup tables
	Bind();

	// Step 2: StaticLink — builds property link chain, constructs InternalStruct
	StaticLink(true);

	// Step 3: Assemble reference token stream for GC
	AssembleReferenceTokenStream();

	// Step 4: Force CDO creation (lazy by default)
	(void)GetDefaultObject();

	UE_LOG(LogClingScriptClass, Log, TEXT("  Finalize complete."));
}

// ============================================================================
// Instance Constructor
// ============================================================================

void UClingScriptClass::StaticConstructor(const FObjectInitializer& ObjectInitializer)
{
	// Follows the standard pattern from Verse/Python/Puerts:
	// 1. Call parent class constructor FIRST (non-negotiable)
	// 2. Then run script-level initialization

	UClass* Class = ObjectInitializer.GetClass();
	if (UClass* SuperClass = Class->GetSuperClass())
	{
		SuperClass->ClassConstructor(ObjectInitializer);
	}

	// TODO: Call C++ script-level constructor if available
	// This would involve:
	//   1. Getting the CppInterface pointer from the object
	//   2. Calling the JIT-compiled default constructor
	//
	// if (UClingScriptClass* ScriptClass = Cast<UClingScriptClass>(Class))
	// {
	//     // Access the per-instance Cling data...
	// }
}

// ============================================================================
// UObject Override — BeginDestroy
// ============================================================================

void UClingScriptClass::BeginDestroy()
{
	// Delete the dedicated interpreter (frees JIT binary, AST, etc.)
	// before the class is fully destroyed.
	if (Interpreter.IsValid())
	{
		Interpreter.DeleteInterpreter();
	}
	Super::BeginDestroy();
}

// ============================================================================
// UStruct Override — Link
// ============================================================================

void UClingScriptClass::Link(FArchive& Ar, bool bRelinkExistingProperties)
{
	Super::Link(Ar, bRelinkExistingProperties);

	// Force AssembleReferenceTokenStream after linking
	// (Follows Optimus UOptimusValueContainerGeneratorClass::Link pattern)
	AssembleReferenceTokenStream(/*bForce=*/true);
}

// ============================================================================
// UField Override — GetPrefixCPP
// ============================================================================

const TCHAR* UClingScriptClass::GetPrefixCPP() const
{
	// Follows Verse "V" prefix convention.
	// Returns "K" for "Kode" (C++ → K) to distinguish from native classes.
	return TEXT("K");
}
