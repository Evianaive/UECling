#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingTypedScriptAsset.h"
#include "Asset/ClingTypedScriptEditor.h"
#include "Asset/ClingTypedScriptFactory.h"
#include "Asset/ClingTypedScriptSource.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetToolsModule.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptClassBrowser.h"
#include "Editor.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "PackageTools.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#include "Widgets/Text/SMultiLineEditableText.h"

struct FClingTypedSaveProbe
{
	static bool Save(FAutomationTestBase& Test, UClingTypedScriptAsset* Asset, const FString& Path,
		const FString& Expected, const FString& Replacement, double& Started, double& Finished)
	{
		auto* Instance = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->FindEditorForAsset(Asset, false);
		if (!Instance || Instance->GetEditorName() != TEXT("ClingTypedScriptEditor"))
		{
			Test.AddError(TEXT("The measured editor tab is no longer open"));
			return false;
		}
		auto& Editor = static_cast<FClingTypedScriptEditor*>(Instance)->GetSourcePane();
		const int32 Index = Editor.FindSource(Path);
		if (Index == INDEX_NONE || !Editor.SourceEditor || !Editor.Sources[Index].Text.Equals(Expected, ESearchCase::CaseSensitive))
		{
			Test.AddError(TEXT("Unexpected editor snapshot before saving"));
			return false;
		}
		if (Index != Editor.SelectedSource)
		{
			Editor.SelectSource(Index);
		}
		Editor.SourceEditor->SetText(FText::FromString(Replacement));
		if (!Editor.HasSourceEdits())
		{
			Test.AddError(TEXT("Missing edits in the displayed Slate source buffer"));
			return false;
		}
		Started = FPlatformTime::Seconds();
		Editor.SaveAndBuild();
		Finished = FPlatformTime::Seconds();
		if (Editor.HasSourceEdits() || !Editor.Sources[Index].SavedText.Equals(Replacement, ESearchCase::CaseSensitive))
		{
			Test.AddError(Editor.Notice.IsEmpty() ? TEXT("Save and Build did not publish this edit") : Editor.Notice.ToString());
			return false;
		}
		return true;
	}

	static void Close(UClingTypedScriptAsset* Asset)
	{
		auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
		if (auto* Instance = Editors->FindEditorForAsset(Asset, false))
		{
			if (Instance->GetEditorName() == TEXT("ClingTypedScriptEditor"))
			{
				static_cast<FClingTypedScriptEditor*>(Instance)->GetSourcePane().ReloadSources();
				Editors->CloseAllEditorsForAsset(Asset);
			}
		}
	}
};

namespace
{
constexpr TCHAR CounterHeaderPath[] = TEXT("Scripts/CounterTypes.h");
constexpr TCHAR ImplementationPath[] = TEXT("Scripts/CounterTypes.cpp");
FString FixturePath(const TCHAR* Name)
{
	const FString Package = FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json"))
		? TEXT("UEClingTypedAssetFixture") : FString(FApp::GetProjectName()) + TEXT("Scripts");
	return TEXT("/Script/") + Package + TEXT(".") + Name;
}
constexpr TCHAR TestAssetFolder[] = TEXT("/Game/UEClingTypedScriptTests");
constexpr TCHAR CounterBody[] = TEXT("return Value + Delta;");
constexpr TCHAR EditedCounterBody[] = TEXT("return Value + Delta + 20;");

bool CheckReceiver(FAutomationTestBase& Test, UObject& Receiver, int32 ExpectedDefault, int32 ExpectedResult)
{
	const FIntProperty* Value = FindFProperty<FIntProperty>(Receiver.GetClass(), TEXT("Value"));
	UFunction* Compute = Receiver.FindFunction(TEXT("Compute"));
	const FIntProperty* Delta = Compute ? FindFProperty<FIntProperty>(Compute, TEXT("Delta")) : nullptr;
	const FIntProperty* ReturnValue = Compute ? CastField<FIntProperty>(Compute->GetReturnProperty()) : nullptr;
	if (!Test.TestTrue(TEXT("Each script class has its own reflected Value and Compute signature"), Value && Delta && ReturnValue))
	{
		return false;
	}
	FStructOnScope Parameters(Compute);
	Delta->SetPropertyValue_InContainer(Parameters.GetStructMemory(), 5);
	Receiver.ProcessEvent(Compute, Parameters.GetStructMemory());
	const int32 ActualDefault = Value->GetPropertyValue_InContainer(&Receiver);
	const int32 ActualResult = ReturnValue->GetPropertyValue_InContainer(Parameters.GetStructMemory());
	Test.AddInfo(FString::Printf(TEXT("%s read back Value=%d and Compute(5)=%d"), *Receiver.GetClass()->GetPathName(), ActualDefault, ActualResult));
	const bool bDefault = Test.TestEqual(TEXT("The receiver has its class's reflected default"), ActualDefault, ExpectedDefault);
	const bool bResult = Test.TestEqual(TEXT("The receiver invokes its class's reflected implementation"), ActualResult, ExpectedResult);
	return bDefault && bResult;
}

struct FTypedAssetTestState
{
	enum class EStep : uint8 { InitialBuild, BodyEdit, Restored };

	EStep Step = EStep::InitialBuild;
	double Deadline = 0;
	double SaveStarted = 0;
	double SaveFinished = 0;
	int32 EditPairs = 1;
	int32 SampleCount = 0;
	FString SourcePath;
	FString OriginalSource;
	FString EditedSource;
	FString PreviousGeneration;
	TArray<uint8> OriginalBytes;
	TStrongObjectPtr<UObject> Counter;
	TStrongObjectPtr<UObject> Limiter;
	TStrongObjectPtr<UClingTypedScriptAsset> MeasuredAsset;
	bool bEdited = false;
	const bool bTestFloat = FParse::Param(FCommandLine::Get(), TEXT("UEClingTestFloatProperty"));
	const bool bDebugGate = FParse::Param(FCommandLine::Get(), TEXT("UEClingTestDebugGate"));
	bool bReloadedForDebugger = false;

	bool CheckFloatProperty(FAutomationTestBase& Test) const
	{
		if (!bTestFloat)
		{
			return true;
		}
		const FFloatProperty* Field = FindFProperty<FFloatProperty>(Limiter->GetClass(), TEXT("MyInt"));
		if (!Test.TestTrue(TEXT("The limiter has an editable float property owned by its class"),
			Field && Field->GetOwnerStruct() == Limiter->GetClass() && Field->HasAnyPropertyFlags(CPF_Edit)))
		{
			return false;
		}
		const float Default = Field->GetPropertyValue_InContainer(Limiter->GetClass()->GetDefaultObject());
		const float Before = Field->GetPropertyValue_InContainer(Limiter.Get());
		if (Step == EStep::InitialBuild)
		{
			Field->SetPropertyValue_InContainer(Limiter.Get(), 42.25f);
		}
		const float Current = Field->GetPropertyValue_InContainer(Limiter.Get());
		Test.AddInfo(FString::Printf(TEXT("MyInt FFloatProperty step=%d default=%.2f before=%.2f current=%.2f"),
			static_cast<int32>(Step), Default, Before, Current));
		return Test.TestEqual(TEXT("The class default stays independent of the instance"), Default, 11.f)
			&& Test.TestEqual(TEXT("The live float survives a method update"), Before, Step == EStep::InitialBuild ? 11.f : 42.25f)
			&& Test.TestEqual(TEXT("Fractional writes reach the live float field"), Current, 42.25f);
	}

	static bool CheckAssetFiles(FAutomationTestBase& Test, const UClingTypedScriptAsset& Asset)
	{
		const bool bHeader = Test.TestEqual(TEXT("The asset references the shared script header"), Asset.HeaderPath, FString(CounterHeaderPath));
		const bool bImplementation = Test.TestTrue(TEXT("The asset references the original implementation"),
			Asset.ImplementationPaths.Num() == 1 && Asset.ImplementationPaths[0] == ImplementationPath);
		return bHeader && bImplementation;
	}

	bool Prepare(FAutomationTestBase& Test)
	{
		if (!bDebugGate && FParse::Value(FCommandLine::Get(), TEXT("UEClingTimingPairs="), EditPairs))
		{
			EditPairs = FMath::Clamp(EditPairs, 1, 20);
		}
		ClingTypedScriptAssets::FSource Header;
		ClingTypedScriptAssets::FSource Implementation;
		FText Error;
		if (!ClingTypedScriptAssets::LoadSource(CounterHeaderPath, Header, Error) ||
			!ClingTypedScriptAssets::LoadSource(ImplementationPath, Implementation, Error))
		{
			Test.AddError(Error.ToString());
			return false;
		}
		OriginalSource = Implementation.Text;
		SourcePath = FPaths::ProjectDir() / ImplementationPath;
		const int32 CounterMethod = OriginalSource.Find(TEXT("UTypedAssetCounter::Compute"));
		const int32 LimiterMethod = OriginalSource.Find(TEXT("UTypedAssetLimiter::Compute"));
		const int32 CounterReturn = CounterMethod == INDEX_NONE ? INDEX_NONE :
			OriginalSource.Find(CounterBody, ESearchCase::CaseSensitive, ESearchDir::FromStart, CounterMethod);
		if (!Test.TestTrue(TEXT("Use the two-class disposable test fixture"), Header.bExists && Implementation.bExists &&
			Header.Text.Contains(TEXT("class UTypedAssetCounter")) && Header.Text.Contains(TEXT("class UTypedAssetLimiter")) &&
			CounterReturn >= 0 && LimiterMethod > CounterReturn))
		{
			return false;
		}
		OriginalBytes = MoveTemp(Implementation.SavedBytes);
		const int32 EditOffset = bTestFloat
			? OriginalSource.Find(CounterBody, ESearchCase::CaseSensitive, ESearchDir::FromStart, LimiterMethod)
			: CounterReturn;
		if (!Test.TestTrue(TEXT("The selected method has the fixture's original body"), EditOffset != INDEX_NONE))
		{
			return false;
		}
		const TCHAR* Replacement = bTestFloat
			? TEXT("return Value + Delta + static_cast<int32>(MyInt * 4.0f);")
			: EditedCounterBody;
		EditedSource = OriginalSource.Left(EditOffset) + Replacement +
			OriginalSource.Mid(EditOffset + UE_ARRAY_COUNT(CounterBody) - 1);
		FString AssetName = TEXT("CounterTypes");
		FString PackageName = FString(TestAssetFolder) / AssetName;
		while (FPackageName::DoesPackageExist(PackageName) || FindPackage(nullptr, *PackageName))
		{
			AssetName = TEXT("CounterTypes_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8);
			PackageName = FString(TestAssetFolder) / AssetName;
		}
		const FString ObjectPath = PackageName + TEXT(".") + AssetName;
		const FString Filename = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());
		UClingTypedScriptFactory* Factory = NewObject<UClingTypedScriptFactory>();
		UClingTypedScriptAsset* Asset = Cast<UClingTypedScriptAsset>(FAssetToolsModule::GetModule().Get().CreateAsset(
			AssetName, TestAssetFolder, UClingTypedScriptAsset::StaticClass(), Factory));
		if (!Test.TestNotNull(TEXT("Create a real typed script asset through its registered factory"), Asset) || !CheckAssetFiles(Test, *Asset))
		{
			return false;
		}
		UPackage* Package = Asset->GetOutermost();
		FSavePackageArgs SaveArgs;
		SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
		if (!Test.TestTrue(TEXT("Save the real typed script asset as a Content Browser package"),
			IFileManager::Get().MakeDirectory(*FPaths::GetPath(Filename), true) &&
			UPackage::SavePackage(Package, Asset, *Filename, SaveArgs) && FPaths::FileExists(Filename)))
		{
			return false;
		}
		FText UnloadError;
		if (!Test.TestTrue(TEXT("Unload the saved asset before reopening it from disk"),
			UPackageTools::UnloadPackages({Package}, UnloadError)))
		{
			Test.AddError(UnloadError.ToString());
			return false;
		}
		Asset = LoadObject<UClingTypedScriptAsset>(nullptr, *ObjectPath);
		if (!Test.TestNotNull(TEXT("Reopen the typed script asset from its .uasset"), Asset) || !CheckAssetFiles(Test, *Asset))
		{
			return false;
		}
		const IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
		if (!Test.TestTrue(TEXT("The saved script asset has a Content Browser Asset Registry entry"),
			Registry.GetAssetByObjectPath(FSoftObjectPath(ObjectPath)).IsValid()))
		{
			return false;
		}
		UAssetEditorSubsystem* AssetEditors = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr;
		if (!Test.TestTrue(TEXT("Open the reloaded script asset through the same asset action as a double-click"),
			AssetEditors && AssetEditors->OpenEditorForAsset(Asset, EToolkitMode::Standalone, nullptr, false)))
		{
			return false;
		}
		IAssetEditorInstance* Editor = AssetEditors->FindEditorForAsset(Asset, false);
		const bool bOpened = Test.TestTrue(TEXT("The asset opens the typed script editor toolkit"),
			Editor && Editor->GetEditorName() == TEXT("ClingTypedScriptEditor"));
		if (bOpened && FParse::Param(FCommandLine::Get(), TEXT("UEClingTestSaveButton")))
		{
			MeasuredAsset.Reset(Asset);
			Test.AddInfo(TEXT("UEClingSaveButton timing starts at Save and Build on the reopened asset."));
		}
		else
		{
			AssetEditors->CloseAllEditorsForAsset(Asset);
		}
		if (!bOpened)
		{
			return false;
		}
		Test.AddInfo(FString::Printf(TEXT("Saved, reloaded and opened %s with the typed script asset editor"), *ObjectPath));
		Deadline = FPlatformTime::Seconds() + (bDebugGate ? 720.0 : 240.0);
		return true;
	}

	bool WriteSource(FAutomationTestBase& Test, const FString& Expected, const FString& Replacement,
		TArray<ClingTypedScriptAssets::FSource>* StaleBuffers = nullptr)
	{
		TArray<ClingTypedScriptAssets::FSource> Sources;
		FText Error;
		if (!ClingTypedScriptAssets::LoadSource(ImplementationPath, Sources.AddDefaulted_GetRef(), Error))
		{
			Test.AddError(Error.ToString());
			return false;
		}
		if (!Test.TestEqual(TEXT("Source on disk still matches the test's editor snapshot"), Sources[0].Text, Expected))
		{
			return false;
		}
		if (StaleBuffers)
		{
			StaleBuffers->Add(Sources[0]);
		}
		if (MeasuredAsset.IsValid())
		{
			return FClingTypedSaveProbe::Save(Test, MeasuredAsset.Get(), ImplementationPath, Expected, Replacement, SaveStarted, SaveFinished);
		}
		Sources[0].Text = Replacement;
		SaveStarted = FPlatformTime::Seconds();
		if (!ClingTypedScriptAssets::SaveSources(Sources, Error))
		{
			Test.AddError(Error.ToString());
			return false;
		}
		SaveFinished = FPlatformTime::Seconds();
		return true;
	}

	void RecordCall(FAutomationTestBase& Test, const ClingFileScripts::FStatus& Status)
	{
		// A source breakpoint may stop the game thread indefinitely. Keep
		// debugger evidence separate from the normal save-to-call samples.
		if (!bDebugGate)
		{
			const double Called = FPlatformTime::Seconds();
			Test.AddInfo(FString::Printf(TEXT("UEClingSaveCall sample=%d job=%s generation=%s step=%d save_ms=%.3f request_ms=%.3f total_ms=%.3f"),
				++SampleCount, *Status.JobId, *Status.ActiveGeneration, static_cast<int32>(Step),
				(SaveFinished - SaveStarted) * 1000.0, Status.ElapsedMs, (Called - SaveStarted) * 1000.0));
		}
	}

	bool CheckEditConflict(FAutomationTestBase& Test, TArray<ClingTypedScriptAssets::FSource>& StaleBuffers)
	{
		StaleBuffers[0].Text += TEXT("\n// A conflicting edit from the stale editor buffer.\n");
		FText Error;
		const bool bRejected = !ClingTypedScriptAssets::SaveSources(StaleBuffers, Error);
		ClingTypedScriptAssets::FSource Current;
		FText LoadError;
		return Test.TestTrue(TEXT("A stale source editor buffer reports a conflict and preserves the newer save"),
			bRejected && !Error.IsEmpty() && ClingTypedScriptAssets::LoadSource(ImplementationPath, Current, LoadError) &&
			Current.Text == EditedSource);
	}

	bool Finish(FAutomationTestBase& Test)
	{
		if (MeasuredAsset.IsValid())
		{
			FClingTypedSaveProbe::Close(MeasuredAsset.Get());
			MeasuredAsset.Reset();
		}
		if (bEdited)
		{
			FString CurrentSource;
			if (FFileHelper::LoadFileToString(CurrentSource, *SourcePath) && CurrentSource == EditedSource)
			{
				Test.TestTrue(TEXT("Restore the original fixture bytes after an interrupted edit"),
					FFileHelper::SaveArrayToFile(OriginalBytes, *SourcePath));
			}
		}
		return true;
	}

	bool CheckLocations(FAutomationTestBase& Test, const ClingFileScripts::FStatus& Status)
	{
		const FString CounterPath = FixturePath(TEXT("TypedAssetCounter"));
		const FString LimiterPath = FixturePath(TEXT("TypedAssetLimiter"));
		const auto* CounterSource = Status.Classes.FindByPredicate([&](const auto& Item) { return Item.ClassPath == CounterPath; });
		const auto* LimiterSource = Status.Classes.FindByPredicate([&](const auto& Item) { return Item.ClassPath == LimiterPath; });
		if (!Test.TestTrue(TEXT("Both classes have distinct declaration lines in the same source header"),
			Status.Classes.Num() == 2 && CounterSource && LimiterSource && CounterSource->SourceLine > 0 &&
			LimiterSource->SourceLine > CounterSource->SourceLine && CounterSource->SourceFile == LimiterSource->SourceFile &&
			FPaths::GetCleanFilename(CounterSource->SourceFile) == TEXT("CounterTypes.h")))
		{
			return false;
		}
		FName CounterItem, LimiterItem;
		FString CounterFile, LimiterFile;
		int32 CounterLine = 0;
		int32 LimiterLine = 0;
		return Test.TestTrue(TEXT("Both class items enumerate with distinct paths and their own edit targets"),
			ClingScriptClassBrowser::FindClassItem(CounterPath, CounterItem, CounterFile, CounterLine) &&
			ClingScriptClassBrowser::FindClassItem(LimiterPath, LimiterItem, LimiterFile, LimiterLine) &&
			CounterItem != LimiterItem && CounterFile == CounterSource->SourceFile && LimiterFile == LimiterSource->SourceFile &&
			CounterLine == CounterSource->SourceLine && LimiterLine == LimiterSource->SourceLine);
	}

	bool Poll(FAutomationTestBase& Test)
	{
		const ClingFileScripts::FStatus Status = ClingFileScripts::GetStatus();
		if (FPlatformTime::Seconds() > Deadline || Status.Phase == TEXT("build_failed") || Status.Phase == TEXT("load_failed") ||
			Status.Phase == TEXT("configuration_required") || Status.Phase == TEXT("restart_required"))
		{
			Test.AddError(FString::Printf(TEXT("Typed script asset step %d stopped in %s: %s (%s)"),
				static_cast<int32>(Step), *Status.Phase, *Status.Message, *Status.LogPath));
			return Finish(Test);
		}
		if (Status.Phase != TEXT("active") || Status.ActiveGeneration.IsEmpty() || Status.ActiveGeneration == PreviousGeneration)
		{
			return false;
		}
		if (bDebugGate)
		{
			const FString Gate = FPaths::ProjectSavedDir() / TEXT("UECling/Debug") /
				LexToString(FPlatformProcess::GetCurrentProcessId());
			const FString Suffix = bReloadedForDebugger ? LexToString(static_cast<int32>(Step)) : TEXT("attach");
			const FString Ready = Gate / (TEXT("ready-") + Suffix);
			if (!FPaths::FileExists(Ready))
			{
				IFileManager::Get().MakeDirectory(*Gate, true);
				FFileHelper::SaveStringToFile(Status.JobId + TEXT("\n") + Status.ActiveGeneration, *Ready,
					FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
			}
			FString Allowed;
			if (!FFileHelper::LoadFileToString(Allowed, *(Gate / (TEXT("continue-") + Suffix))) ||
				Allowed.TrimStartAndEnd() != Status.JobId)
			{
				return false;
			}
			if (!bReloadedForDebugger)
			{
				bReloadedForDebugger = true;
				PreviousGeneration = Status.ActiveGeneration;
				ClingFileScripts::RequestDebugReload();
				return false;
			}
			if (Step == EStep::InitialBuild)
			{
				Test.TestTrue(TEXT("Debugger refresh reuses every object and only re-links"),
					Status.Affected.StartsWith(TEXT("link-")) && !Status.Affected.Contains(TEXT(",")));
			}
		}
		UClass* CounterClass = FindObjectSafe<UClass>(nullptr, *FixturePath(TEXT("TypedAssetCounter")));
		UClass* LimiterClass = FindObjectSafe<UClass>(nullptr, *FixturePath(TEXT("TypedAssetLimiter")));
		if (!Test.TestTrue(TEXT("Both native classes are registered under their exact script paths"),
			CounterClass && LimiterClass && CounterClass != LimiterClass && CounterClass->HasAnyClassFlags(CLASS_Native) &&
			LimiterClass->HasAnyClassFlags(CLASS_Native)) || !CheckLocations(Test, Status))
		{
			return Finish(Test);
		}
		if (Step == EStep::InitialBuild)
		{
			Counter.Reset(NewObject<UObject>(GetTransientPackage(), CounterClass));
			Limiter.Reset(NewObject<UObject>(GetTransientPackage(), LimiterClass));
			TArray<ClingTypedScriptAssets::FSource> StaleBuffers;
			if (!CheckFloatProperty(Test) || !CheckReceiver(Test, *Counter, 7, 12) || !CheckReceiver(Test, *Limiter, 31, 36) ||
				!WriteSource(Test, OriginalSource, EditedSource, &StaleBuffers))
			{
				return Finish(Test);
			}
			bEdited = true;
			if (!CheckEditConflict(Test, StaleBuffers))
			{
				return Finish(Test);
			}
			PreviousGeneration = Status.ActiveGeneration;
			Step = EStep::BodyEdit;
			return false;
		}
		if (!CheckFloatProperty(Test) || !Test.TestTrue(TEXT("The asset save maintains both classes' and existing objects' identities"),
			Counter->GetClass() == CounterClass && Limiter->GetClass() == LimiterClass))
		{
			return Finish(Test);
		}
		if (Step == EStep::BodyEdit)
		{
			// Native C++ must read the same fractional value written through reflection.
			if (!CheckReceiver(Test, *Counter, 7, bTestFloat ? 12 : 32) ||
				!CheckReceiver(Test, *Limiter, 31, bTestFloat ? 205 : 36))
			{
				return Finish(Test);
			}
			RecordCall(Test, Status);
			if (!WriteSource(Test, EditedSource, OriginalSource))
			{
				return Finish(Test);
			}
			bEdited = false;
			PreviousGeneration = Status.ActiveGeneration;
			Step = EStep::Restored;
			return false;
		}
		if (!CheckReceiver(Test, *Counter, 7, 12) || !CheckReceiver(Test, *Limiter, 31, 36))
		{
			return Finish(Test);
		}
		RecordCall(Test, Status);
		if (--EditPairs > 0 && WriteSource(Test, OriginalSource, EditedSource))
		{
			bEdited = true;
			PreviousGeneration = Status.ActiveGeneration;
			Step = EStep::BodyEdit;
			return false;
		}
		return Finish(Test);
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingTypedScriptAssetTest, "UECling.TypedScriptAssets.SaveReload",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingTypedScriptAssetTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestTypedScriptAssets")))
	{
		AddInfo(TEXT("Run in a disposable two-class typed script project with -UEClingTestTypedScriptAssets."));
		return true;
	}
	const TSharedRef<FTypedAssetTestState> State = MakeShared<FTypedAssetTestState>();
	if (!State->Prepare(*this))
	{
		return false;
	}
	AddCommand(new FFunctionLatentCommand([this, State] { return State->Poll(*this); }));
	return true;
}

#endif
