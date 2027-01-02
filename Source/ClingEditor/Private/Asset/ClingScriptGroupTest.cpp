#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "ClingScriptCompileOptions.h"
#include "Asset/ClingScriptDocument.h"
#include "ClingScriptBlueprint.h"
#include "Editor.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"

namespace ClingGroupTest
{
static FString Source(int32 Base)
{
	// Deliberately identical entry, helper, template and function-local
	// variable names. Evaluate also needs the right per-TU TLS call frame.
	return FString::Printf(TEXT(
		"#include \"CoreMinimal.h\"\n#include \"GameFramework/Actor.h\"\n"
		"UCLASS()\nclass AScript : public AActor\n{\nGENERATED_BODY()\npublic:\n"
		"UFUNCTION(BlueprintCallable)\nint32 Step(int32 Value) {\n"
		"  static int32 Calls = 0;\n  return FMath::Max<int32>(Value, 0) + %d + ++Calls;\n}\n"
		"UFUNCTION(BlueprintCallable)\nint32 Evaluate(int32 Value) {\n"
		"  return StaticClass() == GetClass() ? Step(Value) : -77;\n}\n};"), Base);
}

static bool Edit(UClingScriptBlueprint& BP, const FString& Code, FString& Error)
{
	FClingScriptDocument::SetDraft(BP, Code);
	return FClingScriptDocument::Compile(BP, Error);
}

struct FCheckPlay final : IAutomationLatentCommand
{
	FCheckPlay(FAutomationTestBase& Test, TArray<TStrongObjectPtr<UClingScriptBlueprint>>&& Assets, double Begin)
		: Test(Test), Assets(MoveTemp(Assets)), Begin(Begin) {}

	FAutomationTestBase& Test;
	TArray<TStrongObjectPtr<UClingScriptBlueprint>> Assets;
	double Begin;
	double Deadline = FPlatformTime::Seconds() + 90.;
	bool bEnding = false;

	bool Verify(UWorld& World, int32 Index, int32 Expected)
	{
		auto& Asset = *Assets[Index];
		FActorSpawnParameters Spawn;
		Spawn.ObjectFlags |= RF_Transient;
		Spawn.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		AActor* Actor = World.SpawnActor<AActor>(Asset.GeneratedClass, FTransform::Identity, Spawn);
		if (!Test.TestNotNull(TEXT("Actor with bound C++ constructor"), Actor)) return false;
		ON_SCOPE_EXIT { Actor->Destroy(); };
		int32 Result = -1;
		if (!Test.TestTrue(TEXT("Dispatch Evaluate -> Step"), Asset.InvokeMethod(Actor, 5, Result))) return false;
		UE_LOG(LogTemp, Display, TEXT("ClingGroup member=%d actual=%d expected=%d"), Index, Result, Expected);
		return Test.TestEqual(TEXT("Scoped method, native class and local static"), Result, Expected);
	}

	bool Update() override
	{
		UWorld* World = GEditor->PlayWorld;
		if (!bEnding)
		{
			if (!World || !World->HasBegunPlay())
			{
				if (FPlatformTime::Seconds() < Deadline) return false;
				if (World) GEditor->RequestEndPlayMap();
				Test.AddError(TEXT("PIE did not start."));
				return true;
			}
			FString Image;
			const bool bBatch = FClingScriptCompileOptions::Get().bBatchDLLs;
			const bool bExpectSingles = FParse::Param(FCommandLine::Get(), TEXT("ClingGroupExpectStandalone"));
			const bool bExpectBatch = FParse::Param(FCommandLine::Get(), TEXT("ClingGroupExpectBatch"));
			const bool bExpectShared = FParse::Param(FCommandLine::Get(), TEXT("ClingGroupExpectShared"));
			int32 Joined = 0;
			const bool bChanged = FParse::Param(FCommandLine::Get(), TEXT("ClingGroupChanged"));
			for (int32 I = Assets.Num() - 1; I >= 0; --I)
			{
				auto& Asset = *Assets[I];
				FString Path;
				const bool bScoped = Asset.GetCompilerDetail().Split(TEXT("Shared Script Blueprint DLL: "), nullptr, &Path);
				if (bExpectBatch) Test.TestTrue(TEXT("Validated standalone images together"),
					Asset.GetCompilerDetail().Contains(TEXT("batch validation")));
				if (bScoped)
				{
					++Joined;
					Test.TestTrue(TEXT("Joined one image"), !Path.IsEmpty());
					if (Image.IsEmpty()) Image = Path;
					Test.TestEqual(TEXT("Same image for each SBP"), Path, Image);
				}
				if (bExpectShared) Test.TestTrue(TEXT("Used a scoped image"), bScoped);
				if (!bBatch || bExpectSingles || bExpectBatch) Test.TestFalse(TEXT("Used individual images"), bScoped);
				const int32 Base = I * 100 + (bChanged && I == Assets.Num() - 1 ? 10000 : 0);
				if (Asset.HasCompiledMethod()) Verify(*World, I, Base + 6);
				else Test.AddError(TEXT("Missing binding after PIE"));
			}
			UE_LOG(LogTemp, Display, TEXT("ClingGroup PIE members=%d ready_ms=%.2f image=%s"), Assets.Num(),
				(FPlatformTime::Seconds() - Begin) * 1000., *Image);
			bEnding = true;
			Deadline = FPlatformTime::Seconds() + 45.;
			Test.TestTrue(TEXT("Never activate only part of a shared image"), Joined == 0 || Joined == Assets.Num());
			GEditor->RequestEndPlayMap();
			return false;
		}
		if (World)
		{
			if (FPlatformTime::Seconds() < Deadline) return false;
			Test.AddError(TEXT("PIE did not end."));
			return true;
		}
		if (Test.HasAnyErrors()) return true;
		auto* EditorWorld = GEditor->GetEditorWorldContext().World();
		if (!Test.TestNotNull(TEXT("Editor World"), EditorWorld)) return true;
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingGroupReadOnly"))) return true;
		FString Error;
		auto& Changed = *Assets[1];
		const FString Original = Changed.MethodDocument;
		ON_SCOPE_EXIT { Changed.GetPackage()->SetDirtyFlag(false); };
		if (!Edit(Changed, Source(9000), Error)) { Test.AddError(Error); return true; }
		Test.TestFalse(TEXT("One edit leaves the shared image"), Changed.GetCompilerDetail().Contains(TEXT("Shared Script Blueprint DLL: ")));
		for (int32 I = 0; I < Assets.Num(); ++I)
			Verify(*EditorWorld, I, I == 1 ? 9006 : I * 100 + 7);
		Test.TestFalse(TEXT("Reject broken replacement"), Edit(Changed, Source(9000).Replace(TEXT("++Calls"), TEXT("MissingValue")), Error));
		Test.TestFalse(TEXT("Diagnose rejected version"), Error.IsEmpty());
		Verify(*EditorWorld, 1, 9007);
		Verify(*EditorWorld, 0, 8);
		if (!Edit(Changed, Original, Error)) Test.AddError(Error);
		else Verify(*EditorWorld, 1, 106);
		Verify(*EditorWorld, 0, 9);
		return true;
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptGroupTest, "UECling.ScriptBlueprint.SharedDLL",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptGroupTest::RunTest(const FString&)
{
	FString Root;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")) ||
		!FParse::Value(FCommandLine::Get(), TEXT("ClingGroupFixture="), Root))
	{
		AddInfo(TEXT("Use an isolated /Game/ClingGroup_... fixture. Save once with -ClingGroupSeed, then reopen with -ClingGroupExpectBatch. Use -ClingGroupExpectShared when cold, or -UEClingNoBatchScriptDLLs as a control."));
		return true;
	}
	int32 Count = 8;
	FParse::Value(FCommandLine::Get(), TEXT("ClingGroupCount="), Count);
	const bool bSeed = FParse::Param(FCommandLine::Get(), TEXT("ClingGroupSeed"));
	const bool bChange = FParse::Param(FCommandLine::Get(), TEXT("ClingGroupChangeLast"));
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingGroupChanged")) &&
		!FParse::Param(FCommandLine::Get(), TEXT("ClingGroupReadOnly"))) return false;
	if (!GEditor || GEditor->PlayWorld || !Root.StartsWith(TEXT("/Game/ClingGroup_")) ||
		!FPackageName::IsValidLongPackageName(Root) || Count < 2 || Count > 8) return false;
	if (bSeed && bChange) return false;
	const double Begin = FPlatformTime::Seconds();
	TArray<TStrongObjectPtr<UClingScriptBlueprint>> Assets;
	for (int32 I = 0; I < Count; ++I)
	{
		const FString Name = FString::Printf(TEXT("BP_Unit%d"), I);
		const FString Package = Root / Name;
		if (bChange && I != Count - 1) continue;
		if (bSeed || bChange)
		{
			UClingScriptBlueprint* BP = nullptr;
			if (bSeed)
			{
				if (!TestFalse(TEXT("Never replace an existing asset"), FPackageName::DoesPackageExist(Package))) return false;
				auto* Factory = NewObject<UClingScriptBlueprintFactory>();
				BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
					CreatePackage(*Package), FName(*Name), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
			}
			else
			{
				BP = LoadObject<UClingScriptBlueprint>(nullptr, *(Package + TEXT(".") + Name));
				if (!BP || !BP->MethodDocument.Equals(ClingGroupTest::Source(I * 100), ESearchCase::CaseSensitive))
				{
					AddError(TEXT("Only an unmodified, generated ClingGroup fixture may be changed."));
					return false;
				}
			}
			if (!TestNotNull(TEXT("Actor SBP"), BP)) return false;
			Assets.Emplace(BP);
			FString Error;
			const auto Text = ClingGroupTest::Source(I * 100 + (bChange ? 10000 : 0));
			if (!ClingGroupTest::Edit(*BP, Text, Error)) { AddError(Error); return false; }
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			const FString File = FPackageName::LongPackageNameToFilename(Package, FPackageName::GetAssetPackageExtension());
			if (!TestTrue(TEXT("Save accepted asset"), UPackage::SavePackage(BP->GetPackage(), BP, *File, Args))) return false;
		}
		else
		{
			auto* BP = LoadObject<UClingScriptBlueprint>(nullptr, *(Package + TEXT(".") + Name));
			if (!TestTrue(TEXT("No loaded code before PIE"), BP && !BP->HasCompiledMethod())) return false;
			Assets.Emplace(BP);
		}
	}
	if (!bSeed && !bChange)
	{
		ADD_LATENT_AUTOMATION_COMMAND(FStartPIECommand(false));
		FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<ClingGroupTest::FCheckPlay>(*this, MoveTemp(Assets), Begin));
	}
	return true;
}
#endif
