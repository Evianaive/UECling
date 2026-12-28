#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingTypedScriptAsset.h"
#include "Asset/ClingTypedScriptEditor.h"
#include "Asset/ClingTypedScriptFactory.h"
#include "Asset/ClingTypedScriptSource.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingPcmPreparation.h"
#include "Editor.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/PlatformTime.h"
#include "InputCoreTypes.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "HAL/FileManager.h"
#include "Widgets/Text/SMultiLineEditableText.h"
#include "Asset/ClingCppEditorHost.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/Script.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"
#include "Widgets/Input/SEditableTextBox.h"

struct FClingTypedEditorProbe
{
	FString Path = FPaths::ProjectDir() / TEXT("Scripts/CounterTypes.cpp");
	FString Header = FPaths::ProjectDir() / TEXT("Scripts/CounterTypes.h");
	FString Original, Broken, Fixed, Initial, LastJob;
	FString OriginalHeader, UnsupportedHeader;
	TArray<uint8> OriginalBytes, HeaderBytes;
	bool bHeaderCase = false;
	bool bRequestedDefinition = false;
	double NavigationDeadline = 0.0;
	TStrongObjectPtr<UClingTypedScriptAsset> Asset;
	TStrongObjectPtr<UObject> Receiver;
	double Deadline = FPlatformTime::Seconds() + 300;
	int32 Step = 0;

	bool Finish(FAutomationTestBase& Test)
	{
		if (!OriginalBytes.IsEmpty())
		{
			FString Actual;
			if (FFileHelper::LoadFileToString(Actual, *Path) &&
				((!Broken.IsEmpty() && Actual.Equals(Broken, ESearchCase::CaseSensitive)) ||
				(!Fixed.IsEmpty() && Actual.Equals(Fixed, ESearchCase::CaseSensitive))))
			{
				Test.TestTrue(TEXT("Restore the disposable fixture"), FFileHelper::SaveArrayToFile(OriginalBytes, *Path));
			}
		}
		if (!HeaderBytes.IsEmpty() && !UnsupportedHeader.IsEmpty())
		{
			FString Actual;
			if (FFileHelper::LoadFileToString(Actual, *Header) && Actual.Equals(UnsupportedHeader, ESearchCase::CaseSensitive))
			{
				Test.TestTrue(TEXT("Restore the test header"), FFileHelper::SaveArrayToFile(HeaderBytes, *Header));
			}
		}
		if (Asset.IsValid())
		{
			auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
			if (auto* Instance = Editors->FindEditorForAsset(Asset.Get(), false))
			{
				static_cast<FClingTypedScriptEditor*>(Instance)->GetSourcePane().ReloadSources();
				Editors->CloseAllEditorsForAsset(Asset.Get());
			}
		}
		return true;
	}

	bool Compute(FAutomationTestBase& Test, int32 Expected)
	{
		UFunction* Function = Receiver->FindFunction(TEXT("Compute"));
		auto* Argument = Function ? FindFProperty<FIntProperty>(Function, TEXT("Delta")) : nullptr;
		auto* Result = Function ? CastField<FIntProperty>(Function->GetReturnProperty()) : nullptr;
		if (!Function || !Argument || !Result)
		{
			Test.AddError(TEXT("The fixture must expose Compute(int32 Delta)"));
			return false;
		}
		FStructOnScope Frame(Function);
		Argument->SetPropertyValue_InContainer(Frame.GetStructMemory(), 5);
		Receiver->ProcessEvent(Function, Frame.GetStructMemory());
		return Test.TestEqual(TEXT("Previously constructed instance remains callable"),
			Result->GetPropertyValue_InContainer(Frame.GetStructMemory()), Expected);
	}

	bool Poll(FAutomationTestBase& Test)
	{
		auto Status = ClingFileScripts::GetStatus();
		if (FPlatformTime::Seconds() > Deadline || Status.Phase == TEXT("restart_required") ||
			Status.Phase == TEXT("load_failed") || Status.Phase == TEXT("configuration_required") ||
			(Status.Phase == TEXT("build_failed") && Step != 1 && Status.JobId != LastJob))
		{
			Test.AddError(FString::Printf(TEXT("Editor test step %d %s %s"), Step, *Status.Message, *Status.LogPath));
			return Finish(Test);
		}
		if (Status.JobId.IsEmpty() || Status.JobId == LastJob ||
			Status.Phase != (Step == 1 ? TEXT("build_failed") : TEXT("active")))
		{
			return false;
		}
		auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
		if (Step == 0 && !Asset.IsValid())
		{
			const FString Name = TEXT("/Script/") + FString(FApp::GetProjectName()) + TEXT("Scripts.TypedAssetCounter");
			auto* Class = FindObjectSafe<UClass>(nullptr, *Name);
			if (!Class || !FFileHelper::LoadFileToArray(OriginalBytes, *Path))
			{
				Test.AddError(TEXT("Expected the disposable CounterTypes fixture"));
				return Finish(Test);
			}
			Receiver.Reset(NewObject<UObject>(GetTransientPackage(), Class));
			if (!Compute(Test, 12))
			{
				return Finish(Test);
			}
			Asset.Reset(NewObject<UClingTypedScriptAsset>(GetTransientPackage(), NAME_None, RF_Transient));
			Asset->HeaderPath = TEXT("Scripts/CounterTypes.h");
			Asset->ImplementationPaths = {TEXT("Scripts/CounterTypes.cpp")};
			if (!Editors->OpenEditorForAsset(Asset.Get(), EToolkitMode::Standalone, nullptr, false))
			{
				Test.AddError(TEXT("Could not open script editor"));
				return Finish(Test);
			}
		}
		IAssetEditorInstance* Instance = Editors->FindEditorForAsset(Asset.Get(), false);
		if (!Instance || Instance->GetEditorName() != TEXT("ClingTypedScriptEditor"))
		{
			Test.AddError(TEXT("The typed asset editor was not found"));
			return Finish(Test);
		}
		auto& Editor = static_cast<FClingTypedScriptEditor*>(Instance)->GetSourcePane();
		auto& Widget = Editor.SourceEditor;
		if (!Widget || Editor.Sources.Num() != 2)
		{
			Test.AddError(TEXT("Missing Slate source tab or buffer"));
			return Finish(Test);
		}
		if (Step == 0 && bHeaderCase && FParse::Param(FCommandLine::Get(), TEXT("UEClingTestLanguage")))
		{
			if (!Editor.CppEditor)
			{
				Test.AddError(TEXT("Language test needs the hosted editor"));
				return Finish(Test);
			}
			if (NavigationDeadline == 0.0)
			{
				Editor.SelectSource(1);
				NavigationDeadline = FPlatformTime::Seconds() + 90.0;
			}
			Editor.CppEditor->TickLanguageServerForAutomation();
			if (FPlatformTime::Seconds() > NavigationDeadline)
			{
				Test.AddError(FString::Printf(TEXT("%s. %s"),
					bRequestedDefinition ? TEXT("No definition for the script field") : TEXT("Language server did not become ready"),
					*Editor.CppEditor->GetServerStatus().ToString()));
				return Finish(Test);
			}
			if (!bRequestedDefinition && Editor.CppEditor->IsLanguageServerReady())
			{
				TArray<FString> Lines;
				Editor.Sources[1].Text.ParseIntoArrayLines(Lines, false);
				const int32 Row = Lines.IndexOfByPredicate([](const FString& Line) { return Line.Contains(TEXT("return Value + Delta;")); });
				if (Row == INDEX_NONE)
				{
					Test.AddError(TEXT("Missing test reference to the Value field"));
					return Finish(Test);
				}
				Editor.Navigate(FTextLocation(Row, Lines[Row].Find(TEXT("Value")) + 2));
				bRequestedDefinition = true;
				Editor.CppEditor->GoToDefinition();
			}
			if (Editor.SelectedSource != 0)
			{
				return false;
			}
			TArray<FString> Lines;
			Editor.Sources[0].Text.ParseIntoArrayLines(Lines, false);
			const int32 Row = Editor.FileCaret().GetLineIndex();
			if (!Test.TestTrue(TEXT("F12 goes to the declaration in the header"),
				bRequestedDefinition && Lines.IsValidIndex(Row) && Lines[Row].Contains(TEXT("int32 Value = 7;"))))
			{
				return Finish(Test);
			}
			Test.AddInfo(FString::Printf(TEXT("Hosted definition CounterTypes.cpp -> CounterTypes.h:%d"), Row + 1));
			const FModifierKeysState Alt(false, false, false, false, true, false, false, false, false);
			Test.TestTrue(TEXT("Handle the Alt-left chord"), Editor.CppEditor->GetWidget()->OnPreviewKeyDown(
				Editor.CppEditor->GetWidget()->GetCachedGeometry(), FKeyEvent(EKeys::Left, Alt, 0, false, 0, 0)).IsEventHandled());
			Test.TestEqual(TEXT("Alt-left returns to the implementation"), Editor.SelectedSource, 1);
			Editor.CppEditor->GetWidget()->OnPreviewKeyDown(Editor.CppEditor->GetWidget()->GetCachedGeometry(), FKeyEvent(EKeys::Right, Alt, 0, false, 0, 0));
			Test.TestEqual(TEXT("Alt-right returns to the declaration"), Editor.SelectedSource, 0);
			Test.TestEqual(TEXT("History restores the declaration's line"), Editor.FileCaret().GetLineIndex(), Row);
		}
		LastJob = Status.JobId;
		if (Step == 0)
		{
			if (FParse::Param(FCommandLine::Get(), TEXT("UEClingTestCppEditor")))
			{
				if (!Test.TestTrue(TEXT("UECppEditor controls the active widget"), Editor.CppEditor && Editor.CppEditor->GetTextWidget() == Widget))
				{
					return Finish(Test);
				}
				Test.AddInfo(TEXT("Hosted UECppEditor uses the asset's source buffers."));
			}
			if (FParse::Param(FCommandLine::Get(), TEXT("UEClingBasicEditor")))
			{
				Test.TestTrue(TEXT("Explicit basic source widget"), !Editor.CppEditor);
			}
			Initial = Status.ActiveGeneration;
			Editor.SelectSource(1);
			Editor.ExpandIncludes(); // This probe replaces the whole translation unit.
			Original = Editor.Sources[1].Text;
			const FString Body = TEXT("return Value + Delta;");
			const int32 Start = Original.Find(Body, ESearchCase::CaseSensitive);
			if (Start == INDEX_NONE)
			{
				Test.AddError(TEXT("Wrong disposable source"));
				return Finish(Test);
			}
			Fixed = Original.Left(Start) + TEXT("return Value + Delta + 10;") + Original.Mid(Start + Body.Len());
			if (bHeaderCase)
			{
				OriginalHeader = Editor.Sources[0].Text;
				UnsupportedHeader = OriginalHeader.Replace(TEXT("float MyInt"), TEXT("FUnknownScriptField MyInt"), ESearchCase::CaseSensitive);
				if (UnsupportedHeader.Equals(OriginalHeader, ESearchCase::CaseSensitive) ||
					!FFileHelper::LoadFileToArray(HeaderBytes, *Header))
				{
					Test.AddError(TEXT("Expected the disposable float property"));
					return Finish(Test);
				}
				Widget->SetText(FText::FromString(Fixed));
				Editor.SelectSource(0);
				if (Editor.CppEditor)
				{
					Test.TestTrue(TEXT("The host sees an unsaved edit in a background tab"), Editor.CppEditor->HasUnsavedChanges());
				}
				Editor.ExpandIncludes();
				Widget->SetText(FText::FromString(UnsupportedHeader));
				Editor.SelectSource(1);
				if (!Test.TestTrue(TEXT("Both drafts survived switching tabs"),
					Editor.Sources[0].IsModified() && Editor.Sources[1].IsModified() &&
					Widget->GetText().ToString().Equals(Fixed, ESearchCase::CaseSensitive)))
				{
					return Finish(Test);
				}
				const bool bSaved = Editor.CppEditor ? Editor.CppEditor->SaveDocument() : Editor.SaveSourceEdits();
				if (!Test.TestTrue(TEXT("One save publishes the header and implementation"), bSaved && !Editor.HasSourceEdits()))
				{
					return Finish(Test);
				}
				++Step;
				return false;
			}
			Editor.ShowFind(true, false);
			Editor.SearchBox->SetText(FText::FromString(Body));
			Editor.SearchChanged(Editor.SearchBox->GetText());
			Test.TestEqual(TEXT("Search finds both bodies"), Editor.MatchCount, 2);
			Editor.ReplaceBox->SetText(FText::FromString(TEXT("return 123;")));
			Editor.ReplaceNext();
			Test.TestTrue(TEXT("Replace affects the selected body"), Editor.Sources[1].Text.Contains(TEXT("return 123;")));
			Widget->SetText(FText::FromString(Original));
			Editor.ShowFind(false, true);
			Editor.SearchBox->SetText(FText::FromString(TEXT("5")));
			Editor.FindNext(false);
			Test.TestEqual(TEXT("Go to line uses one-based line numbers"), Editor.FileCaret().GetLineIndex(), 4);
			Editor.SelectSource(0);
			Editor.SelectSource(1);
			Test.TestEqual(TEXT("Caret survives a tab switch"), Editor.FileCaret().GetLineIndex(), 4);
			Editor.SelectSource(0);
			Test.TestTrue(TEXT("Return to the in-memory implementation via navigation"),
				Editor.NavigateToSource(FPaths::ConvertRelativePathToFull(Path), 3, 0));
			Test.TestEqual(TEXT("Navigation uses a zero-based line"), Editor.FileCaret().GetLineIndex(), 3);
			Widget->SetText(FText::FromString(Original.Replace(TEXT("Delta"), TEXT("delta"), ESearchCase::CaseSensitive)));
			Test.TestTrue(TEXT("Case-only C++ changes are edits"), Editor.HasSourceEdits());
			Broken = Original.Left(Start) + TEXT("/*测试*/ return Value + MissingOne + MissingTwo;") + Original.Mid(Start + Body.Len());
			Widget->SetText(FText::FromString(Broken));
			if (!Test.TestTrue(TEXT("Save edited Slate buffer"), Editor.HasSourceEdits() && Editor.SaveSourceEdits()))
			{
				return Finish(Test);
			}
			Editor.SelectSource(0);
		}
		else if (Step == 1)
		{
			Test.TestEqual(TEXT("Bad save leaves previous generation active"), Status.ActiveGeneration, Initial);
			Compute(Test, 12);
			if (bHeaderCase)
			{
				const auto* Issue = Status.Diagnostics.FindByPredicate([](const auto& Item)
				{
					return Item.File.EndsWith(TEXT("CounterTypes.h")) && Item.Line > 0 && Item.Message.Contains(TEXT("FUnknownScriptField"));
				});
				if (!Test.TestTrue(TEXT("The reflected type error has its own header location"), Issue != nullptr))
				{
					return Finish(Test);
				}
				Editor.GoToDiagnostic(*Issue);
				Test.TestEqual(TEXT("Diagnostic selects the header"), Editor.SelectedSource, 0);
				Test.TestEqual(TEXT("Reflection diagnostic line"), Editor.FileCaret().GetLineIndex(), Issue->Line - 1);
				Test.AddInfo(FString::Printf(TEXT("Rejected unknown type at CounterTypes.h:%d, original object still returned 12."), Issue->Line));
				Widget->SetText(FText::FromString(OriginalHeader));
				if (!Test.TestTrue(TEXT("Correct the property to float"), Editor.SaveSourceEdits()))
				{
					return Finish(Test);
				}
				++Step;
				return false;
			}
			const auto* Issue = Status.Diagnostics.FindByPredicate([](const auto& Item) { return Item.Message.Contains(TEXT("MissingOne")); });
			if (!Test.TestTrue(TEXT("Show both compile errors"), Issue && Issue->Line && Issue->Column && Editor.IssueCount >= 2))
			{
				return Finish(Test);
			}
			Editor.GoToDiagnostic(*Issue);
			const auto CurrentView = Widget;
			Editor.GoToDiagnostic(*Issue);
			Test.TestTrue(TEXT("A second jump within a file preserves the undo stack's widget"), CurrentView == Widget);
			TArray<FString> Lines;
			Broken.ParseIntoArrayLines(Lines, false);
			Test.TestEqual(TEXT("Diagnostic activates its implementation tab"), Editor.SelectedSource, 1);
			Test.TestEqual(TEXT("Diagnostic line"), Editor.FileCaret().GetLineIndex(), Issue->Line - 1);
			if (Lines.IsValidIndex(Issue->Line - 1))
			{
				Test.TestEqual(TEXT("Diagnostic column after UTF-8 comment"), Editor.FileCaret().GetOffset(),
					Lines[Issue->Line - 1].Find(TEXT("MissingOne")));
			}
			Test.AddInfo(FString::Printf(TEXT("Retained %s, %d diagnostics, jumped to %d:%d"), *Initial.Left(8), Editor.IssueCount, Issue->Line, Issue->Column));
			if (!FFileHelper::SaveStringToFile(Fixed, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				Test.AddError(TEXT("External edit failed"));
				return Finish(Test);
			}
		}
		else if (Step == 2)
		{
			if (bHeaderCase)
			{
				Compute(Test, 22);
				Test.TestTrue(TEXT("Header problem disappeared"), Editor.IssueCount == 0 && Status.Diagnostics.IsEmpty());
				Editor.SelectSource(1);
				Widget->SetText(FText::FromString(Original));
				if (!Test.TestTrue(TEXT("Restore implementation in editor"), Editor.SaveSourceEdits()))
				{
					return Finish(Test);
				}
				++Step;
				return false;
			}
			Test.TestTrue(TEXT("External save refreshed the clean editor buffer"), Editor.Sources[1].Text == Fixed && !Editor.HasSourceEdits());
			Test.TestTrue(TEXT("Old diagnostics cleared"), Editor.IssueCount == 0 && Status.Diagnostics.IsEmpty());
			Compute(Test, 22);
			Widget->SetText(FText::FromString(Fixed + TEXT("\n// Unsaved changes\n")));
			if (!FFileHelper::SaveArrayToFile(OriginalBytes, *Path))
			{
				Test.AddError(TEXT("External restore failed"));
				return Finish(Test);
			}
		}
		else
		{
			TArray<uint8> Current;
			if (bHeaderCase)
			{
				Compute(Test, 12);
				Test.TestTrue(TEXT("Original bytes restored in both tabs"), FFileHelper::LoadFileToArray(Current, *Header) &&
					Current == HeaderBytes && FFileHelper::LoadFileToArray(Current, *Path) && Current == OriginalBytes);
				Test.AddInfo(TEXT("Two-file save rejected, corrected float and reverted body on the same object: 12 -> 22 -> 12."));
				return Finish(Test);
			}
			Test.TestTrue(TEXT("External edit preserves unsaved changes and refuses stale overwrite"),
				Editor.Conflicts.Contains(Editor.Sources[1].RelativePath) && Editor.HasSourceEdits() &&
				!Editor.SaveSourceEdits() && FFileHelper::LoadFileToArray(Current, *Path) && Current == OriginalBytes);
			Compute(Test, 12);
			Test.AddInfo(TEXT("Same instance returned 12 after error, 22 after external fix and 12 after restoration."));
			return Finish(Test);
		}
		++Step;
		return false;
	}
};

struct FClingStarterProbe : FClingTypedEditorProbe
{
	bool bSawModulePreparation = false;
	const bool bActor = FParse::Param(FCommandLine::Get(), TEXT("UEClingTestStarterActor"));
	const bool bEditDuringBuild = FParse::Param(FCommandLine::Get(), TEXT("UEClingTestSaveDuringPcm"));
	FString ReplacedJob;

	bool Finish(FAutomationTestBase& Test)
	{
		if (AActor* Spawned = Cast<AActor>(Receiver.Get()))
		{
			Test.TestTrue(TEXT("Remove the test Actor"), Spawned->GetWorld()->DestroyActor(Spawned, false, false));
			Receiver.Reset();
		}
		return FClingTypedEditorProbe::Finish(Test);
	}

	bool CheckInstance(FAutomationTestBase& Test, int32 Expected)
	{
		FEditorScriptExecutionGuard Guard;
		return Compute(Test, Expected);
	}

	bool PollStarter(FAutomationTestBase& Test)
	{
		const auto Status = ClingFileScripts::GetStatus();
		if (FPlatformTime::Seconds() > Deadline || Status.Phase.EndsWith(TEXT("failed")) ||
			Status.Phase == TEXT("configuration_required") || Status.Phase == TEXT("restart_required"))
		{
			Test.AddError(FString::Printf(TEXT("Starter step %d %s %s"), Step, *Status.Message, *Status.LogPath));
			return Finish(Test);
		}
		auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
		if (!Step)
		{
			auto* Factory = NewObject<UClingTypedScriptFactory>();
			Asset.Reset(CastChecked<UClingTypedScriptAsset>(Factory->FactoryCreateNew(UClingTypedScriptAsset::StaticClass(),
				GetTransientPackage(), TEXT("StarterSample"), RF_Transient, nullptr, GWarn)));
			if (!Asset->HeaderPath.IsEmpty() || !Asset->ImplementationPaths.IsEmpty() ||
				!Editors->OpenEditorForAsset(Asset.Get(), EToolkitMode::Standalone, nullptr, false))
			{
				Test.AddError(TEXT("Run only on an empty disposable Scripts directory without manual configuration."));
				return Finish(Test);
			}
		}
		else if (Status.JobId == LastJob || Status.Phase != TEXT("active"))
		{
			if (!bSawModulePreparation && Status.Phase == TEXT("building") && Status.BuildStage == TEXT("pcm"))
			{
				if (auto* Editor = static_cast<FClingTypedScriptEditor*>(Editors->FindEditorForAsset(Asset.Get(), false)))
				{
					auto& Pane = Editor->GetSourcePane();
					Test.AddInfo(Pane.BuildStatusText().ToString());
					bSawModulePreparation = true;
					if (bEditDuringBuild && Step == 1)
					{
						ReplacedJob = Status.JobId;
						Pane.SelectSource(1);
						Pane.SourceEditor->SetText(FText::FromString(Pane.Sources[1].Text.Mid(Pane.HiddenPrefix.Len()).Replace(
							TEXT("Value + Delta;"), TEXT("Value + Delta + 5;"))));
						if (!Test.TestTrue(TEXT("Save while the first header modules are compiling"),
							Pane.HasSourceEdits() && Pane.SaveSourceEdits())) return Finish(Test);
						Test.AddInfo(FString::Printf(TEXT("Saved a newer body during module preparation of %s"), *ReplacedJob));
					}
				}
			}
			return false;
		}
		auto* Toolkit = static_cast<FClingTypedScriptEditor*>(Editors->FindEditorForAsset(Asset.Get(), false));
		auto* Editor = Toolkit ? &Toolkit->GetSourcePane() : nullptr;
		if (!Editor)
		{
			Test.AddError(TEXT("No editor for script draft"));
			return Finish(Test);
		}
		if (!Step)
		{
			Editor->CreateStarter(bActor);
			const FString Draft = ClingFileScripts::SourceDirectory() / TEXT("ScriptStarterSample");
			if (!Test.TestTrue(TEXT("Both new source files stay in memory until save"),
				Editor->HasSourceEdits() && Editor->Sources.Num() == 2 && Asset->HeaderPath.IsEmpty() &&
				!FPaths::FileExists(FPaths::ProjectDir() / (Draft + TEXT(".h"))) &&
				!FPaths::FileExists(FPaths::ProjectDir() / (Draft + TEXT(".cpp")))) ||
				!Test.TestTrue(TEXT("Save the pair and build"), Editor->SaveSourceEdits() && Asset->HeaderPath == Draft + TEXT(".h")))
			{
				Test.AddInfo(Editor->Notice.ToString());
				return Finish(Test);
			}
			auto* Again = CastChecked<UClingTypedScriptAsset>(NewObject<UClingTypedScriptFactory>()->FactoryCreateNew(
				UClingTypedScriptAsset::StaticClass(), GetTransientPackage(), NAME_None, RF_Transient, nullptr, GWarn));
			Test.TestTrue(TEXT("Discover a saved pair before the first build completes"),
				Again->HeaderPath == Asset->HeaderPath && Again->ImplementationPaths == Asset->ImplementationPaths);
		}
		else if (Step == 1)
		{
			Test.AddInfo(Editor->BuildStatusText().ToString());
			Test.TestEqual(TEXT("The first editor save published the script package"), ClingFileScripts::GetStartupPackage(),
				FName(*(TEXT("/Script/") + FString(FApp::GetProjectName()) + TEXT("Scripts"))));
			if (bEditDuringBuild)
			{
				Test.TestTrue(TEXT("Only the newer request published a class"), !ReplacedJob.IsEmpty() && ReplacedJob != Status.JobId);
				Test.TestTrue(TEXT("The newer request reused the first build's UE modules"), Status.NewPcms == 0 && Status.CachedPcms > 0);
			}
			else if (FParse::Param(FCommandLine::Get(), TEXT("UEClingTestColdModules")))
			{
				Test.TestTrue(TEXT("Show the initial UE module build"), bSawModulePreparation && Status.NewPcms > 0);
				Test.TestEqual(TEXT("No prior PCMs in a new workspace"), Status.CachedPcms, 0);
			}
			const FString Name = TEXT("/Script/") + FString(FApp::GetProjectName()) + TEXT("Scripts.ScriptStarterSample");
			UClass* Class = FindObjectSafe<UClass>(nullptr, *Name);
			if (!Test.TestNotNull(TEXT("Starter class"), Class) ||
				!Test.TestEqual(TEXT("Base class selected in the editor"), Class->GetSuperClass(),
					bActor ? AActor::StaticClass() : UObject::StaticClass()))
			{
				return Finish(Test);
			}
			if (bActor)
			{
				UWorld* World = GEditor->GetEditorWorldContext().World();
				if (!Test.TestNotNull(TEXT("Starter Editor world"), World)) return Finish(Test);
				FActorSpawnParameters Params;
				Params.ObjectFlags = RF_Transient;
				Params.bHideFromSceneOutliner = true;
				Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
				Receiver.Reset(World->SpawnActor(Class, &FTransform::Identity, Params));
			}
			else
			{
				Receiver.Reset(NewObject<UObject>(GetTransientPackage(), Class));
			}
			if (!Test.TestNotNull(TEXT("Starter instance"), Receiver.Get()) || !CheckInstance(Test, bEditDuringBuild ? 17 : 12))
			{
				return Finish(Test);
			}
			Editor->SelectSource(1);
			Editor->SourceEditor->SetText(FText::FromString(Editor->Sources[1].Text.Mid(Editor->HiddenPrefix.Len()).Replace(
				bEditDuringBuild ? TEXT("Value + Delta + 5;") : TEXT("Value + Delta;"), TEXT("Value + Delta + 30;"))));
			if (!Test.TestTrue(TEXT("Save the edited method"), Editor->HasSourceEdits() && Editor->SaveSourceEdits()))
			{
				return Finish(Test);
			}
		}
		else
		{
			Test.AddInfo(Editor->BuildStatusText().ToString());
			Test.TestTrue(TEXT("Body edit reuses UE modules"), Status.NewPcms == 0 && Status.CachedPcms > 0);
			if (CheckInstance(Test, 42))
			{
				Test.AddInfo(bEditDuringBuild ? TEXT("First call used the save made during preparation. Same receiver returned 17 and 42.") :
					TEXT("New draft created the first reflected class. Same receiver returned 12 and 42."));
				Test.AddInfo(bActor ? TEXT("Starter base AActor") : TEXT("Starter base UObject"));
			}
			return Finish(Test);
		}
		LastJob = Status.JobId;
		++Step;
		return false;
	}
};

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingStarterTest, "UECling.TypedScriptAssets.Starter",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingStarterTest::RunTest(const FString&)
{
	if (FParse::Param(FCommandLine::Get(), TEXT("UEClingTestStarter")))
	{
		auto Probe = MakeShared<FClingStarterProbe>();
		AddCommand(new FFunctionLatentCommand([this, Probe]() { return Probe->PollStarter(*this); }));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingFirstUseTest, "UECling.FileScripts.FirstUse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingFirstUseTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingFirstUse"))) return true;
	const FString Folder = FPaths::ProjectDir() / ClingFileScripts::SourceDirectory();
	TArray<ClingTypedScriptAssets::FSource> Pair;
	FText Error;
	if (FPaths::DirectoryExists(Folder) || !ClingFileScripts::GetStartupPackage().IsNone() ||
		!ClingFileScripts::GetStatus().Phase.IsEmpty() ||
		!ClingTypedScriptAssets::MakeStarter(TEXT("FirstUse"), Pair, Error, false))
	{
		AddError(TEXT("Requires a disposable project with no active script directory, profile or previous installation."));
		return false;
	}
	const auto State = MakeShared<FClingStarterProbe>();
	const bool bStagger = FParse::Param(FCommandLine::Get(), TEXT("ClingLooseFilesFirst"));
	if (bStagger)
	{
		ClingFileScripts::RequestBuild();
		if (!TestTrue(TEXT("Build Scripts before the first file does not create a project or job"),
			!FPaths::DirectoryExists(Folder) && ClingFileScripts::GetStatus().JobId.IsEmpty() &&
			ClingFileScripts::GetStatus().Phase == TEXT("waiting_for_sources"))) return false;
	}
	State->Path = FPaths::ProjectDir() / Pair[1].RelativePath;
	State->Header = FPaths::ProjectDir() / Pair[0].RelativePath;
	State->Original = Pair[1].Text;
	State->OriginalHeader = Pair[0].Text;
	const auto WriteNew = [](const FString& File, const FString& Text)
	{
		return FFileHelper::SaveStringToFile(Text, *File, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM,
			&IFileManager::Get(), FILEWRITE_NoReplaceExisting);
	};
	if (!TestTrue(TEXT("External save without an explicit build request"), IFileManager::Get().MakeDirectory(*Folder, true) &&
		WriteNew(State->Path, State->Original) && (bStagger || WriteNew(State->Header, State->OriginalHeader)))) return false;
	if (bStagger && !TestTrue(TEXT("Add a helper header first"), WriteNew(Folder / TEXT("Helper.h"),
		TEXT("// #include \"Helper.generated.h\"\nstruct FHelper {};\n")))) return false;
	const double Start = FPlatformTime::Seconds();
	State->Step = bStagger ? 0 : 1;
	AddCommand(new FFunctionLatentCommand([this, State, Start, WriteNew, Ticks = 0, SawPcm = false]() mutable
	{
		const double Elapsed = FPlatformTime::Seconds() - Start;
		const auto Status = ClingFileScripts::GetStatus();
		if (!State->Step)
		{
			if (!TestTrue(TEXT("Loose source files do not start the compiler"), Status.JobId.IsEmpty() &&
				Status.Phase == TEXT("waiting_for_sources"))) return true;
			if (Elapsed < 1.0) return false;
			TArray<ClingTypedScriptAssets::FSource> Draft;
			FText Notice;
			TestTrue(TEXT("A helper header still allows a draft"),
				ClingTypedScriptAssets::MakeStarter(TEXT("Another"), Draft, Notice, false));
			if (!TestTrue(TEXT("Write first reflected header"), WriteNew(State->Header, State->OriginalHeader))) return true;
			++State->Step;
			return false;
		}
		if ((Elapsed > 8 && Status.JobId.IsEmpty()) || FPlatformTime::Seconds() > State->Deadline ||
			Status.Phase.EndsWith(TEXT("failed")) || Status.Phase == TEXT("configuration_required") ||
			Status.Phase == TEXT("restart_required"))
		{
			AddError(FString::Printf(TEXT("First external save step %d %s %s"), State->Step, *Status.Message, *Status.LogPath));
			return true;
		}
		const auto Pcm = ClingPcm::GetActivity(ClingPcm::EQueue::Scripts);
		if (Status.Phase == TEXT("building"))
		{
			++Ticks;
			SawPcm |= Pcm.Phase == ClingPcm::EPhase::Building && Pcm.Job == Status.JobId &&
				Pcm.ShouldShow(FPlatformTime::Seconds());
		}
		if (Status.Phase != TEXT("active") || Status.JobId == State->LastJob) return false;
		if (State->Step == 1)
		{
			const FString Package = TEXT("/Script/") + FString(FApp::GetProjectName()) + TEXT("Scripts");
			TestEqual(TEXT("Late script package"), ClingFileScripts::GetStartupPackage(), FName(*Package));
			TestTrue(TEXT("Editor kept ticking during the first build"), Ticks > 1);
			if (FParse::Param(FCommandLine::Get(), TEXT("ClingPcmExpectCold")))
			{
				TestTrue(TEXT("The first script writer published live feedback"), SawPcm);
				TestTrue(TEXT("The script cache finished on the same job"), Pcm.Job == Status.JobId &&
					Pcm.Phase == ClingPcm::EPhase::Ready && Pcm.Available > 0 && Status.NewPcms > 0);
			}
			UClass* Class = FindObjectSafe<UClass>(nullptr, *(Package + TEXT(".ScriptFirstUse")));
			if (!TestNotNull(TEXT("New type in the same Editor"), Class)) return true;
			State->Receiver.Reset(NewObject<UObject>(GetTransientPackage(), Class));
			if (!State->CheckInstance(*this, 12)) return true;
			AddInfo(FString::Printf(TEXT("First external save returned 12, %.3f s, %d Editor polls during build"), Elapsed, Ticks));
			FString Body;
			if (!TestTrue(TEXT("External method edit"), FFileHelper::LoadFileToString(Body, *State->Path) &&
				Body == State->Original && FFileHelper::SaveStringToFile(
					Body.Replace(TEXT("Value + Delta;"), TEXT("Value + Delta + 30;")), *State->Path))) return true;
			State->LastJob = Status.JobId;
			++State->Step;
			return false;
		}
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingPcmExpectCold")))
			TestTrue(TEXT("A body-only edit does not announce a new PCM writer"),
				Status.NewPcms == 0 && Pcm.Job != Status.JobId && !Pcm.IsActive());
		if (State->CheckInstance(*this, 42)) AddInfo(TEXT("The original object returned 42 after the external edit."));
		return true;
	}));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingSourceEncodingTest, "UECling.TypedScriptAssets.SourceEncoding",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingSourceEncodingTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestSourceEncoding")))
	{
		AddInfo(TEXT("Use -UEClingTestSourceEncoding on a disposable project."));
		return true;
	}
	const FString Relative = TEXT("Saved/UECling/Encoding-") + FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".cpp");
	const FString Path = FPaths::ProjectDir() / Relative;
	const FString Original = TEXT("// 中文\r\n// LF\nint Count;\r\n");
	if (!FFileHelper::SaveStringToFile(Original, *Path, FFileHelper::EEncodingOptions::ForceUTF8, &IFileManager::Get(), FILEWRITE_NoReplaceExisting))
	{
		AddError(TEXT("Could not write the UTF-8 test file"));
		return false;
	}
	ON_SCOPE_EXIT { IFileManager::Get().Delete(*Path); };
	FText Error;
	TArray<ClingTypedScriptAssets::FSource> Buffer;
	Buffer.AddDefaulted();
	if (!ClingTypedScriptAssets::LoadSource(Relative, Buffer[0], Error))
	{
		AddError(Error.ToString());
		return false;
	}
	TArray<uint8> Expected = Buffer[0].SavedBytes;
	const int32 Offset = Expected.IndexOfByKey(static_cast<uint8>('C'));
	if (!TestTrue(TEXT("The input contains a BOM and Count"), Expected.Num() >= 3 && Expected[0] == 0xef &&
		Expected[1] == 0xbb && Expected[2] == 0xbf && Offset != INDEX_NONE))
	{
		return false;
	}
	Expected[Offset] = 'c';
	TestTrue(TEXT("The editor draft uses LF"), Buffer[0].Text.Equals(TEXT("// 中文\n// LF\nint Count;\n"), ESearchCase::CaseSensitive));
	Buffer[0].Text.ReplaceInline(TEXT("Count"), TEXT("count"), ESearchCase::CaseSensitive);
	if (!Buffer[0].IsModified() || !ClingTypedScriptAssets::SaveSources(Buffer, Error))
	{
		AddError(TEXT("Failed to save the case-only edit. ") + Error.ToString());
		return false;
	}
	TArray<uint8> Bytes;
	return TestTrue(TEXT("Only the ASCII case byte changed. BOM, Chinese characters and CRLF survived."),
		FFileHelper::LoadFileToArray(Bytes, *Path) && Bytes == Expected && !Buffer[0].IsModified());
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingHeaderRecoveryTest, "UECling.TypedScriptAssets.HeaderRecovery",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingHeaderRecoveryTest::RunTest(const FString&)
{
	if (FParse::Param(FCommandLine::Get(), TEXT("UEClingTestHeaderRecovery")))
	{
		auto Probe = MakeShared<FClingTypedEditorProbe>();
		Probe->bHeaderCase = true;
		AddCommand(new FFunctionLatentCommand([this, Probe]() { return Probe->Poll(*this); }));
	}
	else
	{
		AddInfo(TEXT("Use -UEClingTestHeaderRecovery with the disposable float property project."));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingTypedEditorTest, "UECling.TypedScriptAssets.Diagnostics",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingTypedEditorTest::RunTest(const FString&)
{
	if (FParse::Param(FCommandLine::Get(), TEXT("UEClingTestTypedEditor")))
	{
		auto Probe = MakeShared<FClingTypedEditorProbe>();
		AddCommand(new FFunctionLatentCommand([this, Probe]() { return Probe->Poll(*this); }));
	}
	else
	{
		AddInfo(TEXT("Use -UEClingTestTypedEditor with the disposable two-class project."));
	}
	return true;
}

#endif
