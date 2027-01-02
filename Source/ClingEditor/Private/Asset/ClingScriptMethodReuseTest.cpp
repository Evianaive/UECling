// Copyright 2027 Evianaive
// SPDX-License-Identifier: Apache-2.0

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ClingMethodBuild.h"
#include "ClingScriptBlueprint.h"
#include "ClingScriptCompileEvents.h"
#include "Editor.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/ScopeExit.h"
#include "UObject/Script.h"
#include "UObject/StructOnScope.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptMethodReuseTest, "UECling.ScriptBlueprint.MethodReuse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptMethodReuseTest::RunTest(const FString&)
{
	if (!FApp::IsUnattended() || (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")) &&
		!FParse::Param(FCommandLine::Get(), TEXT("ClingSpacingPlayback"))))
	{
		AddInfo(TEXT("Run unattended with -ClingScriptMethodTest."));
		return true;
	}
	// A project may supply the full PCG panel used to capture the demo. The
	// built-in fixture exercises dispatch between methods without any plugins.
	FString File, Source;
	const bool bPanel = FParse::Value(FCommandLine::Get(), TEXT("ClingSpacingFixture="), File);
	if (bPanel)
	{
		if (!FFileHelper::LoadFileToString(Source, *File) || !Source.Contains(TEXT("FVector::DistSquared(")))
		{
			AddError(TEXT("Expected the PCG spacing source fixture."));
			return false;
		}
	}
	else
	{
		Source = TEXT(R"cpp(#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
UCLASS()
class ASBP_NativeSpacing : public AActor
{
    GENERATED_BODY()
public:
    UFUNCTION(BlueprintCallable)
    TArray<int32> CountNeighbors(const TArray<FVector>& Positions)
    {
        constexpr double R = 100.0;
        const int32 N = FVector::DistSquared(Positions[0],Positions[1]) < R*R ? Weight() : 0;
        return {N, N};
    }
    UFUNCTION(BlueprintCallable)
    int32 Weight() { return 1; }
    UFUNCTION(BlueprintCallable)
    int32 Check() { return Weight(); }
};
)cpp");
	}
	const FString Name = TEXT("SBP_NativeSpacing");
	const FString Path = TEXT("/Game/ClingSlotTest_") + FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT("/") + Name;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = AActor::StaticClass();
	TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), CreatePackage(*Path), FName(*Name), RF_Public | RF_Standalone, nullptr, GWarn)));
	if (!BP.IsValid()) return false;
	FAssetRegistryModule::AssetCreated(BP.Get());
	ON_SCOPE_EXIT { FAssetRegistryModule::AssetDeleted(BP.Get()); };
	if (!bPanel)
	{
		// Reopening and editing a method in Slate may change LF to CRLF
		// in only that method. A round trip must remain the same Worker TU.
		const FString LF = Source.Replace(TEXT("\r\n"), TEXT("\n"));
		const FString CRLF = LF.Replace(TEXT("100.0;\n"), TEXT("100.0;\r\n"));
		FClingScriptDocument Disk, Tab;
		FClingMethodSource First, Second;
		FString Error;
		if (LF == CRLF || !FClingScriptDocument::Parse(*BP.Get(), LF, Disk, Error) ||
			!FClingScriptDocument::Parse(*BP.Get(), CRLF, Tab, Error) ||
			!Disk.PreviewWorker(*BP.Get(), First, Error) || !Tab.PreviewWorker(*BP.Get(), Second, Error))
		{
			AddError(TEXT("Could not preview line ending variants. ") + Error);
			return false;
		}
		if (!TestTrue(TEXT("Slate line endings preserve the compiled body"),
			First.Code.Equals(Second.Code, ESearchCase::CaseSensitive))) return false;
		auto CanSplit = [&](const FString& Code, bool bExpected)
		{
			FClingScriptDocument Doc;
			FClingMethodSource Preview;
			FString Why;
			if (!FClingScriptDocument::Parse(*BP.Get(), Code, Doc, Why) || !Doc.PreviewWorker(*BP.Get(), Preview, Why))
			{
				AddError(Why);
				return false;
			}
			return TestEqual(TEXT("Check body projection boundaries"), Preview.Edit.IsValid(), bExpected);
		};
		if (!CanSplit(Source.Replace(TEXT("return 1;"), TEXT("return static_cast<int32>(1);")), true) ||
			!CanSplit(Source.Replace(TEXT("return 1;"), TEXT("static/* storage */int32 N = 1; return N;")), false) ||
			!CanSplit(Source.Replace(TEXT("return 1;"), TEXT("static\nint32 N = 1; return N;")), false) ||
			!CanSplit(Source.Replace(TEXT("return 1;"), TEXT("return __COUNTER__;")), false)) return false;
	}
	AActor* Instance = nullptr;
	TArray<FString> Notifications;
	bool bLastSuccess = false;
	const FDelegateHandle Handle = ClingScriptCompileEvents::OnFinished().AddLambda(
		[&](UObject* Asset, bool bOK, const FString& Id)
		{
			if (Asset != BP.Get()) return;
			Notifications.Add(Id);
			bLastSuccess = bOK;
		});
	ON_SCOPE_EXIT
	{
		ClingScriptCompileEvents::OnFinished().Remove(Handle);
		if (IsValid(Instance)) Instance->Destroy();
	};
	auto Run = [&](const TCHAR* Label, const FString& Text, int32 Expected, bool bFail = false)
	{
		const int32 Before = Notifications.Num();
		const double Start = FPlatformTime::Seconds();
		FClingScriptDocument::SetDraft(*BP.Get(), Text);
		FClingMethodBuild Job(BP->GetPathName());
		FString Error;
		if (!FClingScriptDocument::Compile(*BP.Get(), Error, &Job) || !Job.HasStarted())
		{
			AddError(FString(Label) + TEXT(" queue: ") + Error);
			return false;
		}
		TestEqual(TEXT("No notification at launch"), Notifications.Num(), Before);
		while (!Job.Poll(false))
		{
			if (FPlatformTime::Seconds() - Start > 180.0)
			{
				AddError(TEXT("Timed out waiting for the spacing fixture."));
				return false;
			}
			FPlatformProcess::SleepNoStats(.002f);
		}
		const bool bOK = FClingScriptDocument::Compile(*BP.Get(), Error, &Job);
		const double Ms = (FPlatformTime::Seconds() - Start) * 1000.;
		if (bOK == bFail || (bFail && !Error.Contains(TEXT("DistSquaredMistype"))) ||
			Notifications.Num() != Before + 1 || Notifications.Last() != Job.Trace.GetId() || bLastSuccess != bOK)
		{
			AddError(FString(Label) + TEXT(" result or event mismatch: ") + Error);
			return false;
		}
		if (!Instance) Instance = GEditor->GetEditorWorldContext().World()->SpawnActor<AActor>(BP->GeneratedClass);
		if (!IsValid(Instance) || Instance->GetClass() != BP->GeneratedClass) return false;
		UFunction* Function = Instance->FindFunction(TEXT("CountNeighbors"));
		if (!Function || Function->NumParms != 2) return false;
		const auto* In = FindFProperty<FArrayProperty>(Function, TEXT("Positions"));
		const auto* Out = CastField<FArrayProperty>(Function->GetReturnProperty());
		const auto* Vector = In ? CastField<FStructProperty>(In->Inner) : nullptr;
		if (!Vector || Vector->Struct != TBaseStructure<FVector>::Get() || !Out || !CastField<FIntProperty>(Out->Inner)) return false;
		// A method-only change must work on both the original actor and one
		// allocated through the current class binding after the edit.
		AActor* Fresh = Instance->GetWorld()->SpawnActor<AActor>(BP->GeneratedClass);
		if (!IsValid(Fresh)) return false;
		ON_SCOPE_EXIT { Fresh->Destroy(); };
		for (AActor* Target : {Instance, Fresh})
		{
			FStructOnScope Args(Function);
			auto* Mem = Args.GetStructMemory();
			*In->ContainerPtrToValuePtr<TArray<FVector>>(Mem) = {FVector::ZeroVector, FVector(15., 0., 150.)};
			FEditorScriptExecutionGuard ScriptGuard;
			Target->ProcessEvent(Function, Mem);
			const auto& Result = *Out->ContainerPtrToValuePtr<TArray<int32>>(Mem);
			if (Result.Num() != 2 || Result[0] != Expected || Result[1] != Expected)
			{
				AddError(FString::Printf(TEXT("%s expected two values of %d, got count=%d first=%d"),
					Label, Expected, Result.Num(), Result.IsEmpty() ? -1 : Result[0]));
				return false;
			}
		}
		UE_LOG(LogTemp, Display, TEXT("SBP-Spacing label=%s elapsed_ms=%.2f result=%d success=%d timeline=%s"),
			Label, Ms, Expected, bOK, *Notifications.Last());
		return true;
	};
	const FString Flat = Source.Replace(TEXT("FVector::DistSquared("), TEXT("FVector::DistSquaredXY("));
	if (!Run(TEXT("initial"), Source, 0) || !Run(TEXT("flat"), Flat, 1) ||
		!Run(TEXT("distance"), Source, 0) || !Run(TEXT("flat-again"), Flat, 1) ||
		!Run(TEXT("misspelling"), Source.Replace(TEXT("FVector::DistSquared("), TEXT("FVector::DistSquaredMistype(")), 1, true) ||
		!Run(TEXT("radius"), Source.Replace(TEXT("100.0;"), TEXT("200.0;")), 1)) return false;
	if (bPanel)
	{
		for (int32 I = 0; I < 4; ++I)
		{
			const FString Changed = Source.Replace(TEXT("100.0;"), *FString::Printf(TEXT("%d.0;"), I % 2 ? 200 + I : 105 + I));
			if (!Run(*FString::Printf(TEXT("unique-%d"), I), Changed, I % 2)) return false;
		}
		return true;
	}
	const FString Weighted = Source.Replace(TEXT("100.0;"), TEXT("200.0;")).Replace(TEXT("return 1;"), TEXT("return 3;"));
	const FString Both = Weighted.Replace(TEXT("return 3;"), TEXT("return 4;")).Replace(TEXT("200.0;"), TEXT("210.0;"));
	return Run(TEXT("second-slot"), Weighted, 3) &&
		Run(TEXT("third-slot"), Weighted.Replace(TEXT("return Weight();"), TEXT("return Weight() + 1;")), 3) &&
		Run(TEXT("third-slot-restore"), Weighted, 3) &&
		Run(TEXT("template"), Weighted.Replace(TEXT("return 3;"), TEXT("TArray<int32> A = {5}; return A[0];")), 5) &&
		Run(TEXT("two-new-bodies"), Both, 4) &&
		Run(TEXT("includes"), TEXT("#include \"Math/Vector.h\"\n") + Both, 4);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingSingleMethodTest, "UECling.ScriptBlueprint.SingleMethod",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingSingleMethodTest::RunTest(const FString&)
{
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Run unattended with -ClingScriptMethodTest."));
		return true;
	}
	const FString Name = TEXT("SBP_SingleMethod");
	const FString Path = TEXT("/Game/ClingSingle_") + FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT("/") + Name;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = AActor::StaticClass();
	TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), CreatePackage(*Path), FName(*Name), RF_Public | RF_Standalone, nullptr, GWarn)));
	if (!BP.IsValid()) return false;
	FAssetRegistryModule::AssetCreated(BP.Get());
	AActor* First = nullptr;
	ON_SCOPE_EXIT
	{
		if (IsValid(First)) First->Destroy();
		FAssetRegistryModule::AssetDeleted(BP.Get());
	};
	const FString Source = TEXT(R"cpp(#include "GameFramework/Actor.h"
UCLASS()
class ASBP_SingleMethod : public AActor
{
    GENERATED_BODY()
public:
    UFUNCTION(BlueprintCallable)
    int32 Score() const { return 11; }
};
)cpp");
	auto Run = [&](const FString& Code, int32 Expected, bool bFail = false)
	{
		const auto Before = BP->MethodRevision;
		FClingScriptDocument::SetDraft(*BP.Get(), Code);
		FString Error;
		const bool bOK = FClingScriptDocument::Compile(*BP.Get(), Error);
		if (bOK == bFail || (bFail && (Before != BP->MethodRevision || !Error.Contains(TEXT("MissingScore")))))
		{
			AddError(TEXT("Unexpected single-method result. ") + Error);
			return false;
		}
		if (bFail) FClingScriptDocument::DiscardDraft(*BP.Get());
		UWorld* World = GEditor->GetEditorWorldContext().World();
		if (!First) First = World->SpawnActor<AActor>(BP->GeneratedClass);
		AActor* Fresh = World->SpawnActor<AActor>(BP->GeneratedClass);
		ON_SCOPE_EXIT { if (IsValid(Fresh)) Fresh->Destroy(); };
		for (AActor* Target : {First, Fresh})
		{
			if (!IsValid(Target) || Target->GetClass() != BP->GeneratedClass) return false;
			UFunction* Fn = Target->FindFunction(TEXT("Score"));
			const auto* Return = Fn ? CastField<FIntProperty>(Fn->GetReturnProperty()) : nullptr;
			if (!Return) return false;
			FStructOnScope Args(Fn);
			FEditorScriptExecutionGuard Guard;
			Target->ProcessEvent(Fn, Args.GetStructMemory());
			if (!TestEqual(TEXT("Old and fresh actors run the accepted body"),
				Return->GetPropertyValue_InContainer(Args.GetStructMemory()), Expected)) return false;
		}
		return true;
	};
	const FString NewBody = Source.Replace(TEXT("11;"), TEXT("22;"));
	if (!Run(Source, 11) || !Run(NewBody, 22) ||
		!Run(Source.Replace(TEXT("11;"), TEXT("MissingScore;")), 22, true) ||
		!Run(Source, 11) || !Run(NewBody, 22)) return false;
	// A changed prefix invalidates the reversible pair. A new template
	// then exercises the full-image path again under the new context.
	const FString Changed = TEXT("#include \"Containers/Array.h\"\n") + Source;
	return Run(Changed, 11) &&
		Run(Changed.Replace(TEXT("return 11;"), TEXT("TArray<int32> N = {33}; return N[0];")), 33);
}
#endif
