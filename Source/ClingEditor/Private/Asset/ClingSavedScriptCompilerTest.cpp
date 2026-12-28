#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "AssetToolsModule.h"
#include "ClingScriptBlueprint.h"
#include "CoreGlobals.h"
#include "Framework/Commands/InputBindingManager.h"
#include "Framework/Commands/UICommandList.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace
{
struct FSavedScriptTest
{
	FString Root = FPaths::ProjectSavedDir() / TEXT("UECling");
	FString Fixture;
	FString SentSource;
	FString ActiveBeforeFailure;
	FString PriorGeneration;
	FString ConcurrentSource;
	TSet<FString> ObservedBuilds;
	TSharedPtr<FClingScriptBlueprintEditor> Editor;
	UClingScriptBlueprint* Asset = nullptr;
	double Deadline = 0.0;
	int32 Step = 0;

	FString IndexPath() const
	{
		return Root / TEXT("ScriptCache/active.json");
	}

	bool Save(FAutomationTestBase& Test, FString Source)
	{
		SentSource = MoveTemp(Source);
		Asset->Modify();
		Asset->SourceCode = SentSource;
		Asset->MarkPackageDirty();
		const TSharedPtr<FUICommandInfo> Command = FInputBindingManager::Get().FindCommandInContext(
			TEXT("AssetEditor"), TEXT("SaveAsset"));
		const bool bDirtyBefore = Asset->GetOutermost()->IsDirty();
		// FApp::IsUnattended is always true in UE Automation. Use the engine's
		// supported scripted save policy for this call through the real toolkit.
		TGuardValue<bool> ScriptedSave(GIsRunningUnattendedScript, true);
		const bool bExecuted = Command.IsValid() && Editor->GetToolkitCommands()->TryExecuteAction(Command.ToSharedRef());
		const FString Filename = FPackageName::LongPackageNameToFilename(Asset->GetOutermost()->GetName(),
			FPackageName::GetAssetPackageExtension());
		const bool bSaved = FPaths::FileExists(Filename);
		Test.AddInfo(FString::Printf(TEXT("Toolkit SaveAsset registered=%d executed=%d asset=%d dirty_before=%d dirty_after=%d disk=%d"),
			Command.IsValid(), bExecuted, Asset->IsAsset(), bDirtyBefore, Asset->GetOutermost()->IsDirty(), bSaved));
		return bExecuted && bDirtyBefore && bSaved && !Asset->GetOutermost()->IsDirty();
	}

	FString BuildMatchingSource(const FString& ExpectedSource, bool bRequireFinished)
	{
		TArray<FString> Directories;
		const FString Builds = Root / TEXT("ScriptBuilds");
		IFileManager::Get().FindFiles(Directories, *(Builds / TEXT("script-*")), false, true);
		for (const FString& Id : Directories)
		{
			if (ObservedBuilds.Contains(Id))
			{
				continue;
			}
			const FString Directory = Builds / Id;
			FString Received;
			if (FFileHelper::LoadFileToString(Received, *(Directory / TEXT("Script.cpp"))) && Received == ExpectedSource &&
				(!bRequireFinished || FPaths::FileExists(Directory / TEXT("compiler.log"))))
			{
				ObservedBuilds.Add(Id);
				return Id;
			}
		}
		return {};
	}

	bool ValidateReadback(FAutomationTestBase& Test, const FString& Generation, int32 Expected)
	{
		FString Index;
		FFileHelper::LoadFileToString(Index, *IndexPath());
		Test.TestTrue(TEXT("Active index refers to the build for this saved source"),
			Index.Contains(FString::Printf(TEXT("\"current\":\"%s\""), *Generation)));
		UClass* Type = FindObject<UClass>(nullptr, TEXT("/Script/UEClingCachedScripts.SdkAcceptanceActor"));
		UObject* Probe = Type ? Type->GetDefaultObject() : nullptr;
		UFunction* Function = Probe ? Probe->FindFunction(TEXT("EvaluateScriptValue")) : nullptr;
		if (!Test.TestNotNull(TEXT("Current Runtime's reflected evaluator"), Function))
		{
			return false;
		}
		struct { int32 ReturnValue; } Params{ MIN_int32 };
		Probe->ProcessEvent(Function, &Params);
		Test.AddInfo(FString::Printf(TEXT("Toolkit save generation=%s reflected_value=%d"), *Generation, Params.ReturnValue));
		return Test.TestEqual(TEXT("Reflected value from the real saved edit"), Params.ReturnValue, Expected);
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingSavedScriptCompilerTest, "UECling.SDK.ToolkitSave",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingSavedScriptCompilerTest::RunTest(const FString&)
{
	const TSharedRef<FSavedScriptTest> State = MakeShared<FSavedScriptTest>();
	FString FixturePath;
	if (!FParse::Value(FCommandLine::Get(), TEXT("UEClingSavedScriptTestFixture="), FixturePath))
	{
		AddInfo(TEXT("Requires a new SDK acceptance project and -UEClingSavedScriptTestFixture."));
		return true;
	}

	const FString PackageName = TEXT("/Game/SdkTest/CompileActor");
	if (!TestTrue(TEXT("Use an empty disposable test project"),
			!FPackageName::DoesPackageExist(PackageName) && !FPaths::FileExists(State->IndexPath()) &&
			!FPaths::DirectoryExists(State->Root / TEXT("ScriptBuilds"))) ||
		!TestTrue(TEXT("Same-generation catalog fixture present"),
			FFileHelper::LoadFileToString(State->Fixture, *FixturePath) &&
			State->Fixture.Contains(TEXT("std::vector<int32_t> Values{Input, 10};"))))
	{
		return false;
	}
	UClingScriptBlueprintFactory* Factory = UClingScriptBlueprintFactory::ForInlineDocument();
	State->Asset = Cast<UClingScriptBlueprint>(FAssetToolsModule::GetModule().Get().CreateAsset(
		TEXT("CompileActor"), TEXT("/Game/SdkTest"), UClingScriptBlueprint::StaticClass(), Factory));
	if (!TestNotNull(TEXT("Real Script Blueprint asset"), State->Asset))
	{
		return false;
	}
	// This fixture exercises the legacy full-source profile, not Evaluate.
	State->Asset->bNativeMethod = false;
	State->Editor = MakeShared<FClingScriptBlueprintEditor>();
	State->Editor->InitEditor(EToolkitMode::Standalone, nullptr, State->Asset);
	State->Deadline = FPlatformTime::Seconds() + 600.0;
	if (!TestTrue(TEXT("Save asset through the normal toolkit command"), State->Save(*this, State->Fixture)))
	{
		return false;
	}

	AddCommand(new FFunctionLatentCommand([this, State]()
	{
		const auto Finish = [&State]()
		{
			State->Editor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed);
			State->Editor.Reset();
			return true;
		};
		if (FPlatformTime::Seconds() > State->Deadline)
		{
			AddError(FString::Printf(TEXT("Timed out in toolkit save test step %d"), State->Step));
			return Finish();
		}

		const FString Generation = State->BuildMatchingSource(State->SentSource, State->Step != 3);
		if (Generation.IsEmpty())
		{
			return false;
		}
		switch (State->Step++)
		{
		case 0:
			if (!State->ValidateReadback(*this, Generation, 32) ||
				!TestTrue(TEXT("Save an independent valid edit"), State->Save(*this, State->Fixture.Replace(
					TEXT("Values{Input, 10}"), TEXT("Values{Input, 110}")))))
			{
				return Finish();
			}
			break;
		case 1:
			State->PriorGeneration = Generation;
			if (!State->ValidateReadback(*this, Generation, 132) ||
				!FFileHelper::LoadFileToString(State->ActiveBeforeFailure, *State->IndexPath()) ||
				!TestTrue(TEXT("Save an intentional compile failure"),
					State->Save(*this, State->Fixture + TEXT("\n#error intentional_saved_source_failure\n"))))
			{
				return Finish();
			}
			break;
		case 2:
		{
			FString Log, Active;
			FFileHelper::LoadFileToString(Log, *(State->Root / TEXT("ScriptBuilds") / Generation / TEXT("compiler.log")));
			FFileHelper::LoadFileToString(Active, *State->IndexPath());
			if (!TestTrue(TEXT("Worker diagnosed the error in the newly saved source"),
					Log.Contains(TEXT("error: intentional_saved_source_failure"))) ||
				!TestEqual(TEXT("Failed compilation preserves the disk index"), Active, State->ActiveBeforeFailure) ||
				!State->ValidateReadback(*this, State->PriorGeneration, 132) ||
				!TestTrue(TEXT("Save the first of two rapid valid edits"), State->Save(*this, State->Fixture.Replace(
					TEXT("Values{Input, 10}"), TEXT("Values{Input, 210}")))))
			{
				return Finish();
			}
			break;
		}
		case 3:
			State->ConcurrentSource = Generation;
			if (!TestTrue(TEXT("Save again while the earlier generation is pending adoption"),
					State->Save(*this, State->Fixture.Replace(TEXT("Values{Input, 10}"), TEXT("Values{Input, 310}")))))
			{
				return Finish();
			}
			break;
		case 4:
		{
			FString Index;
			FFileHelper::LoadFileToString(Index, *State->IndexPath());
			TestFalse(TEXT("Superseded edit was never staged for adoption"),
				FPaths::DirectoryExists(State->Root / TEXT("ScriptCache") / State->ConcurrentSource));
			TestTrue(TEXT("The last edit directly replaces the last good generation"), Index.Contains(
				FString::Printf(TEXT("\"previous\":\"%s\""), *State->PriorGeneration)));
			State->ValidateReadback(*this, Generation, 332);
			return Finish();
		}
		}
		return false;
	}));
	return true;
}

#endif
