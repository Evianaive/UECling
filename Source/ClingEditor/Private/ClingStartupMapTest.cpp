#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "ClingFileScriptWorkspace.h"

#include "AssetRegistry/IAssetRegistry.h"
#include "Editor.h"
#include "Engine/ObjectReferencer.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "FileHelpers.h"
#include "GameFramework/Actor.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/SavePackage.h"
#include "UObject/UnrealType.h"

namespace
{
// Use Tools/ScriptCompiler/examples/ActorAndNative in a disposable project.
// Never load the map from this check. It must have been opened by UE itself.
constexpr const TCHAR* StartupMap = TEXT("/Game/UEClingStartupProbe");
constexpr const TCHAR* ReferencePackage = TEXT("/Game/UEClingStartupReferences");
constexpr int32 SavedScore = 731;

bool SaveScriptReferences(FAutomationTestBase& Test)
{
	const FString Package = FString::Printf(TEXT("/Script/%sScripts."), FApp::GetProjectName());
	UClass* Holder = FindObjectSafe<UClass>(nullptr, TEXT("/Script/Engine.ObjectReferencer"));
	UClass* Class = FindObjectSafe<UClass>(nullptr, *(Package + TEXT("ScriptScoreBoard")));
	UScriptStruct* Summary = FindObjectSafe<UScriptStruct>(nullptr, *(Package + TEXT("ScriptScoreSummary")));
	if (!Test.TestTrue(TEXT("Types required by the asset"), Holder && Class && Summary)) return false;
	UPackage* Asset = CreatePackage(ReferencePackage);
	auto* Object = static_cast<UObjectReferencer*>(NewObject<UObject>(Asset, Holder,
		TEXT("UEClingStartupReferences"), RF_Public | RF_Standalone));
	Object->ReferencedObjects.Add(Class);
	Object->ReferencedObjects.Add(Summary);
	FSavePackageArgs Args;
	Args.TopLevelFlags = RF_Public | RF_Standalone;
	const FString Path = FPackageName::LongPackageNameToFilename(ReferencePackage, FPackageName::GetAssetPackageExtension());
	return Test.TestTrue(TEXT("Save disposable references"), UPackage::SavePackage(Asset, Object, *Path, Args));
}

// Run in a fresh editor with a saved references fixture, no usable startup
// receipt and the initial file build still pending. Do not wait for a build
// here: the synchronous package load itself has to make the types available.
bool CheckStartupImport(FAutomationTestBase& Test)
{
	IAssetRegistry* Registry = IAssetRegistry::Get();
	if (!Registry || !FPackageName::DoesPackageExist(ReferencePackage)) return false;
	Registry->WaitForPackage(ReferencePackage);
	if (!Test.TestNull(TEXT("Reference package is unopened"), FindPackage(nullptr, ReferencePackage)) ||
		!Test.TestFalse(TEXT("Startup types are still pending"), ClingFileScripts::HasCanonicalTypes())) return false;

	UPackage* Package = LoadPackage(nullptr, ReferencePackage, LOAD_None);
	if (!Test.TestNotNull(TEXT("Loaded non-map package"), Package) ||
		!Test.TestTrue(TEXT("Hard import waited for the file script"), ClingFileScripts::HasCanonicalTypes())) return false;
	UObject* Asset = FindObjectSafe<UObject>(Package, TEXT("UEClingStartupReferences"));
	UClass* Holder = FindObjectSafe<UClass>(nullptr, TEXT("/Script/Engine.ObjectReferencer"));
	if (!Test.TestTrue(TEXT("Reference holder was restored"), Asset && Holder && Asset->IsA(Holder))) return false;
	const FString Prefix = ClingFileScripts::GetStartupPackage().ToString() + TEXT(".");
	auto* Class = FindObjectSafe<UClass>(nullptr, *(Prefix + TEXT("ScriptScoreBoard")));
	auto* Struct = FindObjectSafe<UScriptStruct>(nullptr, *(Prefix + TEXT("ScriptScoreSummary")));
	const auto& Saved = static_cast<UObjectReferencer*>(Asset)->ReferencedObjects;
	return Test.TestTrue(TEXT("Class and struct resolved on the initial load"),
		Class && Struct && Saved.Contains(Class) && Saved.Contains(Struct));
}

void CheckMissingImport(FAutomationTestBase& Test)
{
	UWorld* World = GEditor->GetEditorWorldContext().World();
	Test.TestTrue(TEXT("Unrelated entry map opened"), World && World->GetPackage()->GetName() == TEXT("/Engine/Maps/Entry"));
	UPackage* Asset = LoadPackage(nullptr, ReferencePackage, LOAD_NoWarn | LOAD_Quiet);
	if (!Test.TestNotNull(TEXT("Load non-map package"), Asset)) return;
	const FString Path = FPackageName::LongPackageNameToFilename(ReferencePackage, FPackageName::GetAssetPackageExtension());
	Test.TestFalse(TEXT("Engine refuses to overwrite a package missing script imports"),
		GEditor->IsPackageOKToSave(Asset, Path, GWarn));
	UPackage* Other = CreatePackage(TEXT("/Game/UEClingUnrelatedProbe"));
	Test.TestTrue(TEXT("Unrelated package is writable"), GEditor->IsPackageOKToSave(Other, TEXT(""), GWarn));
}

bool CheckScore(FAutomationTestBase& Test, bool bCreate)
{
	const FString Package = FString::Printf(TEXT("/Script/%sScripts."), FApp::GetProjectName());
	UClass* Class = FindObjectSafe<UClass>(nullptr, *(Package + TEXT("ScriptScoreBoard")));
	UScriptStruct* Summary = FindObjectSafe<UScriptStruct>(nullptr, *(Package + TEXT("ScriptScoreSummary")));
	if (!Test.TestTrue(TEXT("Canonical class and struct are registered"), Class && Class->IsChildOf<AActor>() && Summary))
	{
		return false;
	}
	UWorld* World = bCreate ? FAutomationEditorCommonUtils::CreateNewMap() : GEditor->GetEditorWorldContext().World();
	if (!Test.TestTrue(TEXT("Expected editor world"), World && (bCreate || World->GetPackage()->GetName() == StartupMap)))
	{
		return false;
	}
	AActor* Board = nullptr;
	if (bCreate)
	{
		Board = World->SpawnActor<AActor>(Class);
	}
	else
	{
		for (TActorIterator<AActor> It(World, Class); It; ++It)
		{
			if (!Test.TestNull(TEXT("Exactly one board"), Board)) return false;
			Board = *It;
		}
	}
	const auto* Member = FindFProperty<FObjectPropertyBase>(Class, TEXT("Score"));
	UObject* Component = Member && Board ? Member->GetObjectPropertyValue_InContainer(Board) : nullptr;
	const auto* Data = Component ? FindFProperty<FStructProperty>(Component->GetClass(), TEXT("Summary")) : nullptr;
	const auto* Total = FindFProperty<FIntProperty>(Summary, TEXT("Total"));
	if (!Test.TestTrue(TEXT("Actor, default component and script struct"), Data && Data->Struct == Summary && Total))
	{
		return false;
	}
	void* Value = Data->ContainerPtrToValuePtr<void>(Component);
	if (bCreate)
	{
		Total->SetPropertyValue_InContainer(Value, SavedScore);
		const FString File = FPackageName::LongPackageNameToFilename(StartupMap, FPackageName::GetMapPackageExtension());
		return Test.TestTrue(TEXT("Save disposable map"), FEditorFileUtils::SaveMap(World, File));
	}
	const int32 ReadBack = Total->GetPropertyValue_InContainer(Value);
	Test.AddInfo(FString::Printf(TEXT("startup_map=%s actor=%s summary.total=%d"), StartupMap, *Board->GetPathName(), ReadBack));
	return Test.TestEqual(TEXT("Persisted non-default value"), ReadBack, SavedScore);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingFileStartupMapTest, "UECling.FileScripts.StartupMap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingFileStartupMapTest::RunTest(const FString&)
{
	FString Mode;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingStartupProbe="), Mode))
	{
		AddInfo(TEXT("Use -ClingStartupProbe=create|load|fallback|blocked|references|syncimport|importfail in an isolated ActorAndNative project."));
		return true;
	}
	if (Mode == TEXT("syncimport") && !FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		return CheckStartupImport(*this);
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")) ||
		(Mode != TEXT("create") && Mode != TEXT("load") && Mode != TEXT("fallback") && Mode != TEXT("blocked") &&
			Mode != TEXT("references") && Mode != TEXT("importfail")) ||
		(Mode == TEXT("references") && (FPackageName::DoesPackageExist(ReferencePackage) || !FApp::IsUnattended())) ||
		(Mode == TEXT("create") && (FPackageName::DoesPackageExist(StartupMap) || !FApp::IsUnattended())))
	{
		AddError(TEXT("Invalid startup probe mode, disabled watcher, or unsafe creation request."));
		return false;
	}
	const double Deadline = FPlatformTime::Seconds() + 240.;
	AddCommand(new FFunctionLatentCommand([this, Mode, Deadline]
	{
		const auto Status = ClingFileScripts::GetStatus();
		const bool bFailed = Status.Phase == TEXT("build_failed") || Status.Phase == TEXT("configuration_required") ||
			Status.Phase == TEXT("load_failed");
		if (Status.Phase != TEXT("active") && !bFailed && Status.Phase != TEXT("migration_required") &&
			Status.Phase != TEXT("blueprint_errors") && FPlatformTime::Seconds() < Deadline)
		{
			return false;
		}
		AddInfo(FString::Printf(TEXT("startup_probe=%s phase=%s active=%s"), *Mode, *Status.Phase, *Status.ActiveGeneration));
		if (Mode == TEXT("importfail"))
		{
			TestTrue(TEXT("No usable script generation"), bFailed && Status.ActiveGeneration.IsEmpty());
			CheckMissingImport(*this);
		}
		else if (Mode == TEXT("blocked"))
		{
			TestTrue(TEXT("Build failed without a usable generation"), bFailed && Status.ActiveGeneration.IsEmpty());
			TestNull(TEXT("Missing script does not load the map"), FindPackage(nullptr, StartupMap));
		}
		else
		{
			TestTrue(TEXT("Expected build outcome"), (Mode == TEXT("fallback") ? bFailed : Status.Phase == TEXT("active"))
				&& !Status.ActiveGeneration.IsEmpty());
			if (CheckScore(*this, Mode == TEXT("create")) && Mode == TEXT("references"))
			{
				SaveScriptReferences(*this);
			}
		}
		return true;
	}));
	return true;
}
#endif
