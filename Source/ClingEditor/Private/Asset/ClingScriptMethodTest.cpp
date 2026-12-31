#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "ClingBlueprintFunctionLibrary.h"
#include "ClingScriptBlueprint.h"
#include "Editor.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/SavePackage.h"
#include "UObject/Script.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"
#include <type_traits>

namespace ClingScriptMethodTest
{
template <typename T>
concept CExposesMethodAddress = requires(T& Binding, FName Name)
{
	Binding.Entries.FindChecked(Name).Invoke;
};

static_assert(!CExposesMethodAddress<FClingMethodBinding>, "A caller cannot retain a revision's implementation address.");
static_assert(!std::is_copy_constructible_v<FClingMethodBinding> && !std::is_copy_assignable_v<FClingMethodBinding>);
static_assert(std::is_move_constructible_v<FClingMethodBinding> && std::is_move_assignable_v<FClingMethodBinding>);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptMethodTest, "UECling.ScriptBlueprint.NativeMethod",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptMethodTest::RunTest(const FString&)
{
	using namespace ClingScriptMethodEditor;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Run with -ClingScriptMethodTest to compile the fixture in the external worker."));
		return true;
	}
	FString Reload;
	const bool bReload = FParse::Value(FCommandLine::Get(), TEXT("ClingMethodReload="), Reload);
	const bool bSave = !bReload && FParse::Param(FCommandLine::Get(), TEXT("ClingMethodSave"));
	const FString Name = TEXT("BP_ScriptMethod_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString PackageName = TEXT("/Game/") + Name;
	UClingScriptBlueprint* BP = nullptr;
	if (bReload)
	{
		BP = LoadObject<UClingScriptBlueprint>(nullptr, *Reload);
	}
	else
	{
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			bSave ? CreatePackage(*PackageName) : GetTransientPackage(), FName(*Name),
			bSave ? RF_Public | RF_Standalone | RF_Transactional : RF_Transient, nullptr, GWarn));
	}
	if (!TestNotNull(TEXT("Script Blueprint"), BP)) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Hold(BP);
	TestTrue(TEXT("Native method mode persisted"), BP->bNativeMethod);
	TestFalse(TEXT("No saved code address"), BP->HasCompiledMethod());
	FString Error;
	const FString Body = TEXT("Score += FMath::Max<int32>(Value, 0);\nOffset.X += Value;\nreturn Score + static_cast<int32>(Offset.X);");
	if (!bReload)
	{
		BP->MethodDocument.Reset(); // Pre-document compatibility path.
		TestFalse(TEXT("Reject raw pointers"), AddField(*BP, TEXT("Raw"), TEXT("void*"), Error));
		TestFalse(TEXT("Reject reserved name"), AddField(*BP, TEXT("Value"), TEXT("int32"), Error));
		TestFalse(TEXT("Reject invalid C++ name"), AddField(*BP, TEXT("Bad-Name"), TEXT("int32"), Error));
		if (!AddField(*BP, TEXT("Score"), TEXT("int32"), Error) || !AddField(*BP, TEXT("Offset"), TEXT("FVector"), Error))
		{
			AddError(Error);
			return false;
		}
		TestFalse(TEXT("Reject duplicate"), AddField(*BP, TEXT("Score"), TEXT("float"), Error));
		for (const FString& Type : LegacyFieldTypes())
		{
			if (Type == TEXT("int32") || Type == TEXT("FVector")) continue;
			if (!AddField(*BP, TEXT("TestField_") + Type, Type, Error))
			{
				AddError(Type + TEXT(" property: ") + Error);
				return false;
			}
		}
		BP->SourceCode = Body;
	}
	TestEqual(TEXT("Source body"), BP->SourceCode, Body);
	TestEqual(TEXT("Blueprint fields"), BP->NewVariables.Num(), LegacyFieldTypes().Num());
	FClingScriptDocument Original;
	if (!FClingScriptDocument::Parse(*BP, FClingScriptDocument::Read(*BP), Original, Error))
	{
		AddError(TEXT("Original asset projection: ") + Error);
		return false;
	}
	TestEqual(TEXT("All original fields and the original method"), Original.Members.Num(), BP->NewVariables.Num() + 1);
	TestEqual(TEXT("Project legacy body without rewriting it"), Original.Content(*Original.Find(TEXT("Evaluate"))), Body);
	TestTrue(TEXT("Reading a projection does not create a draft"), !BP->bHasMethodDraft && (bReload || BP->MethodDocument.IsEmpty()));
	if (!Build(*BP, Error))
	{
		AddError(TEXT("Build: ") + Error);
		return false;
	}
	if (bSave)
	{
		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Public | RF_Standalone;
		const FString File = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());
		if (!TestTrue(TEXT("Save test Blueprint"), UPackage::SavePackage(BP->GetOutermost(), BP, *File, Args))) return false;
		UE_LOG(LogTemp, Display, TEXT("ClingMethod fixture=%s"), *BP->GetPathName());
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingMethodUI")))
	{
		auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
		TestTrue(TEXT("Open asset editor"), Editors->OpenEditorForAsset(BP));
		IAssetEditorInstance* Instance = Editors->FindEditorForAsset(BP, false);
		if (!TestNotNull(TEXT("Editor instance"), Instance)) return false;
		TestEqual(TEXT("Script toolkit"), Instance->GetEditorName(), FName(TEXT("ClingActorScriptEditor")));
		UE_LOG(LogTemp, Display, TEXT("ClingMethod toolkit=%s"), *Instance->GetEditorName().ToString());
		Editors->CloseAllEditorsForAsset(BP);
	}
	UFunction* Method = BP->GeneratedClass->FindFunctionByName(TEXT("Evaluate"));
	UFunction* Bridge = UClingBlueprintFunctionLibrary::StaticClass()->FindFunctionByName(TEXT("InvokeClingMethod"));
	if (!TestTrue(TEXT("VM forwarder"), Method && !Method->Script.IsEmpty()) ||
		!TestTrue(TEXT("Native UHT bridge"), Bridge && Bridge->HasAnyFunctionFlags(FUNC_Native))) return false;
	auto* In = FindFProperty<FIntProperty>(Method, TEXT("Value"));
	auto* Out = FindFProperty<FIntProperty>(Method, TEXT("ReturnValue"));
	auto* Score = FindFProperty<FIntProperty>(BP->GeneratedClass, TEXT("Score"));
	auto* Offset = FindFProperty<FStructProperty>(BP->GeneratedClass, TEXT("Offset"));
	if (!TestTrue(TEXT("Reflected ABI"), In && Out && Score && Offset && Offset->Struct == TBaseStructure<FVector>::Get()))
		return false;
	TestTrue(TEXT("Instance editable"), !Score->HasAnyPropertyFlags(CPF_DisableEditOnInstance));
	UE_LOG(LogTemp, Display, TEXT("ClingMethod schema fields=%d"), BP->NewVariables.Num());
	UWorld* World = GEditor->GetEditorWorldContext().World();
	if (!TestNotNull(TEXT("Test world"), World)) return false;
	FActorSpawnParameters Spawn;
	Spawn.ObjectFlags = RF_Transient;
	Spawn.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	AActor* First = World->SpawnActor<AActor>(BP->GeneratedClass, Spawn);
	AActor* Second = World->SpawnActor<AActor>(BP->GeneratedClass, Spawn);
	ON_SCOPE_EXIT { if (First) First->Destroy(); if (Second) Second->Destroy(); };
	if (!TestTrue(TEXT("Two instances"), First && Second)) return false;
	// Keep the exact handles acquired before either compile. Rebinding here
	// would hide a stale target. This contract covers method-body edits only.
	const auto OriginalExec = Bridge->GetNativeFunc();
	// Force the call through the pointer captured here, even in optimized builds.
	int32 (*volatile OriginalEntry)(UObject*, int32) = &UClingBlueprintFunctionLibrary::InvokeClingMethod;
	auto SavedCallback = TDelegate<int32(int32)>::CreateUFunction(First, Method->GetFName());
	const auto CheckSavedEntry = [&](const TCHAR* Phase, int32 Input, int32 Expected)
	{
		const bool bSameMethod = First->FindFunction(TEXT("Evaluate")) == Method;
		const bool bSameExec = OriginalExec && OriginalExec == Bridge->GetNativeFunc();
		if (!TestTrue(TEXT("Same Blueprint method"), bSameMethod) ||
			!TestTrue(TEXT("Same native exec"), bSameExec) ||
			!TestTrue(TEXT("Original callback still bound"), SavedCallback.IsBound())) return false;
		FEditorScriptExecutionGuard ScriptGuard;
		const int32 FromCallback = SavedCallback.Execute(Input);
		const int32 FromEntry = OriginalEntry(First, Input);
		UE_LOG(LogTemp, Display, TEXT("ClingStable phase=%s same_method=%d same_exec=%d input=%d delegate=%d native=%d"),
			Phase, bSameMethod, bSameExec, Input, FromCallback, FromEntry);
		return TestEqual(TEXT("Saved delegate"), FromCallback, Expected) &&
			TestEqual(TEXT("Saved native entry"), FromEntry, Expected);
	};
	const auto Call = [=](AActor* Object, int32 Value)
	{
		FStructOnScope Params(Method);
		In->SetPropertyValue_InContainer(Params.GetStructMemory(), Value);
		FEditorScriptExecutionGuard ScriptGuard;
		Object->ProcessEvent(Method, Params.GetStructMemory());
		return Out->GetPropertyValue_InContainer(Params.GetStructMemory());
	};
	Score->SetPropertyValue_InContainer(First, 10);
	const int32 A = Call(First, 3);
	const int32 B = Call(Second, 2);
	TestEqual(TEXT("First result"), A, 16);
	TestEqual(TEXT("Independent result"), B, 4);
	TestEqual(TEXT("Mutated integer"), Score->GetPropertyValue_InContainer(First), 13);
	TestEqual(TEXT("Mutated FVector"), Offset->ContainerPtrToValuePtr<FVector>(First)->X, 3.0);
	// Zero is a read-only call for the initial body. It preserves the state
	// used by the original actor-isolation and compiler-failure checks.
	if (!CheckSavedEntry(TEXT("initial"), 0, 16)) return false;
	auto ChangeBody = [&](const TCHAR* BodyText)
	{
		FClingScriptDocument::SetDraft(*BP, Original.Replace(*Original.Find(TEXT("Evaluate")), BodyText));
	};
	ChangeBody(TEXT("return MissingMethodSymbol + ;"));
	TestFalse(TEXT("Broken body rejected"), Build(*BP, Error));
	TestFalse(TEXT("Diagnostic supplied"), Error.IsEmpty());
	if (!CheckSavedEntry(TEXT("rejected"), 0, 16)) return false;
	const int32 Previous = Call(First, 1);
	TestEqual(TEXT("Old entry remains active"), Previous, 18);
	ChangeBody(TEXT("return Score * Value;"));
	if (!Build(*BP, Error)) { AddError(Error); return false; }
	if (!CheckSavedEntry(TEXT("updated"), 3, 42)) return false;
	const int32 Updated = Call(First, 3);
	TestEqual(TEXT("Revised code, original object"), Updated, 42);
	// A second asset publishes the same named method and export with a
	// different body. Neither the DLL nor the receiver can be selected by name alone.
	const FString OtherName = TEXT("BP_Other_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	TStrongObjectPtr<UClingScriptBlueprint> Other(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), CreatePackage(*(TEXT("/Temp/") + OtherName)), FName(*OtherName),
		RF_Transient, nullptr, GWarn)));
	if (!TestNotNull(TEXT("Other asset"), Other.Get())) return false;
	Other->MethodDocument.Reset();
	Other->SourceCode = TEXT("return 1000 + Value;");
	if (!Build(*Other.Get(), Error)) { AddError(Error); return false; }
	const int32 Distinct = UClingBlueprintFunctionLibrary::InvokeClingMethod(Other->GeneratedClass->GetDefaultObject(), 3);
	TestEqual(TEXT("Other asset has independent method"), Distinct, 1003);
	if (!CheckSavedEntry(TEXT("other_asset"), 3, 42)) return false;
	TestEqual(TEXT("Original implementation stays bound"), Call(First, 3), 42);
	// Same actor, same state and input, only the body changes.
	ChangeBody(TEXT("return Score * Value + 100;"));
	if (!Build(*BP, Error)) { AddError(Error); return false; }
	if (!CheckSavedEntry(TEXT("updated_again"), 3, 142)) return false;
	TestEqual(TEXT("Unchanged state across both body edits"), Score->GetPropertyValue_InContainer(First), 14);
	TestEqual(TEXT("Original graph invokes the latest body"), Call(First, 3), 142);
	if (!AddField(*Other.Get(), TEXT("NewScore"), TEXT("int32"), Error)) { AddError(Error); return false; }
	int32 Unused = 0;
	const bool bStale = Other->InvokeMethod(Other->GeneratedClass->GetDefaultObject(), 3, Unused);
	TestFalse(TEXT("Old implementation refuses changed schema"), bStale);
	UE_LOG(LogTemp, Display, TEXT("ClingMethod other=%d stale_invoked=%d"), Distinct, bStale);
	UE_LOG(LogTemp, Display, TEXT("ClingMethod reload=%d graph_bytes=%d native=%d results=%d,%d fallback=%d updated=%d"),
		bReload, Method->Script.Num(), Bridge->HasAnyFunctionFlags(FUNC_Native), A, B, Previous, Updated);
	return true;
}
#endif
