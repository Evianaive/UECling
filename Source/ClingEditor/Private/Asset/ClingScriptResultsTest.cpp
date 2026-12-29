// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingViewTestUtils.h"
#include "Asset/SClingScriptResults.h"
#include "Asset/SClingScriptViews.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ClingScriptBlueprint.h"
#include "Editor.h"
#include "FindInBlueprintManager.h"
#include "Framework/Docking/TabManager.h"
#include "GameFramework/Actor.h"
#include "K2Node_CallFunction.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "Widgets/Docking/SDockTab.h"

namespace ClingResultsTest
{
static TSharedPtr<SClingScriptViews> FindView(const TSharedRef<SWidget>& Widget)
{
	if (Widget->GetType() == TEXT("SClingScriptViews")) return StaticCastSharedRef<SClingScriptViews>(Widget);
	FChildren* Children = Widget->GetChildren();
	for (int32 I = 0; Children && I < Children->Num(); ++I)
		if (auto View = FindView(Children->GetChildAt(I))) return View;
	return nullptr;
}

struct FWindow
{
	TStrongObjectPtr<UClingScriptBlueprint> Asset;
	TSharedPtr<SClingScriptViews> View;
	TSharedPtr<FTabManager> Tabs;

	~FWindow()
	{
		if (!GEditor || !Asset.IsValid()) return;
		Asset->GetPackage()->SetDirtyFlag(false);
		GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Asset.Get());
	}

	bool Create(const FString& Folder, const FString& Name, const FString& Body, bool bActor, bool bPersistent = false)
	{
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = bActor ? AActor::StaticClass() : UObject::StaticClass();
		Asset.Reset(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			CreatePackage(*(Folder / Name)), *Name, RF_Transactional | (bPersistent ? RF_Public | RF_Standalone : RF_Transient),
			nullptr, GWarn)));
		if (!Asset.IsValid()) return false;
		FClingScriptDocument::SetDraft(*Asset, FClingScriptDocument::EmptyClass(*Asset).Replace(TEXT("};"), *(Body + TEXT("\n};"))));
		return true;
	}

	bool Open()
	{
		auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
		if (!Editors->FindEditorForAsset(Asset.Get(), false) && !Editors->OpenEditorForAsset(Asset.Get())) return false;
		auto* Editor = Editors->FindEditorForAsset(Asset.Get(), false);
		Tabs = Editor ? Editor->GetAssociatedTabManager() : nullptr;
		if (!Tabs || !Tabs->HasTabSpawner(ClingScriptResults::References) || !Tabs->HasTabSpawner(ClingScriptResults::Compiler)) return false;
		auto Source = Tabs->TryInvokeTab(ClingScriptBlueprintSourceTabId);
		if (Source) View = FindView(Source->GetContent());
		return View.IsValid();
	}

	bool Docked(FName Id) const
	{
		auto Panel = Tabs->FindExistingLiveTab(Id);
		auto Source = Tabs->FindExistingLiveTab(ClingScriptBlueprintSourceTabId);
		return Panel && Panel->IsForeground() && Panel->GetTabManagerPtr() == Tabs && Panel->GetParentDockTabStack()
			&& Source && Source->IsForeground() && Source->GetParentDockTabStack() != Panel->GetParentDockTabStack();
	}

	bool Capture(const TCHAR* File) const
	{
		FString Screens;
		if (!FParse::Value(FCommandLine::Get(), TEXT("ClingResultsCapture="), Screens)) return true;
		auto Window = FSlateApplication::Get().FindWidgetWindow(View.ToSharedRef());
		return Window && ClingViewTest::Capture(Window->GetContent(), Screens, File);
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptResultsTest, "UECling.ScriptBlueprint.CompilerResults",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptResultsTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using namespace ClingResultsTest;
	const auto Actor = MakeShared<FWindow>();
	const FString Body = TEXT("    UFUNCTION(BlueprintCallable)\n    int32 Score(int32 Value) { /* 积分 */ return Value + MissingBonus; }\n\n")
		TEXT("    UFUNCTION(BlueprintCallable)\n    int32 Total(int32 Value)\n    {\n        return Value * MissingScale;\n    }");
	const FString Folder = TEXT("/Temp/ClingResults_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8);
	if (!TestTrue(TEXT("Actor source and results spawners"), Actor->Create(Folder, TEXT("BP_ScoreRules"), Body, true)
		&& Actor->Open())) return false;
	auto View = Actor->View;
	View->SwitchTo(SClingScriptViews::EView::Members);
	if (!TestTrue(TEXT("Both methods parsed"), View->Doc.Find(TEXT("Score")) && View->Doc.Find(TEXT("Total")))) return false;
	const FString Source = FClingScriptDocument::Read(*Actor->Asset);
	const int32 ScoreLine = View->Doc.Find(TEXT("Score"))->Line;
	const auto Items = ClingScriptDiagnostics::Parse(FString::Printf(TEXT(
		"BP_ScoreRules.Score.cpp(%d,2): warning C4100: unused\nD:\\Source\\Other.h:10:1: note: declared here\nLine 4: bad type"),
		ScoreLine), Actor->Asset->GetName(), View->Doc, Source, false);
	if (!TestTrue(TEXT("MSVC, external Clang and parser locations"), Items.Num() == 3 && Items[0]->bInScript &&
		Items[0]->Severity == TEXT("warning") && !Items[1]->bInScript && Items[2]->bInScript && Items[2]->Line == 4)) return false;
	const auto Panel = View->ResultPanel(ClingScriptResults::Compiler);
	Panel->Publish(Source, TEXT("output"), Items, false);
	Panel->bWarnings = false;
	Panel->ApplyFilter();
	TestTrue(TEXT("Filter does not discard the raw text"), Panel->Visible.Num() == 2 && Panel->Raw == TEXT("output"));
	Panel->bWarnings = true;
	if (!TestTrue(TEXT("Real worker request"), View->StartDocumentCompile(true) && View->PendingCompile && Panel->bPending)) return false;
	AddCommand(new FFunctionLatentCommand([this, Actor, Source, Phase = 0, Deadline = FPlatformTime::Seconds() + 115.]() mutable
	{
		auto V = Actor->View;
		auto P = V->CompilerPanel;
		if (FPlatformTime::Seconds() > Deadline) { AddError(TEXT("Timed out waiting for compiler results")); return true; }
		if (V->PendingCompile) return false;
		if (Phase == 0)
		{
			AddInfo(TEXT("Worker diagnostics: ") + P->Raw.Left(900));
			if (!TestTrue(TEXT("Failed job opens its own dock, keeps draft"), Actor->Docked(ClingScriptResults::Compiler)
				&& P->bFailed && !P->bPending && Actor->Asset->MethodDraft == Source) ||
				!TestTrue(TEXT("Two mapped errors"), P->Errors >= 2 && P->Visible.Num() >= 2 && V->MethodErrors.Num() == 2)) return true;
			V->OnPreviewKeyDown(FGeometry(), FKeyEvent(EKeys::F8, FModifierKeysState(), 0, false, 0, 0));
			if (!TestTrue(TEXT("First error selects the one-line body, accounting for UTF-8"), V->Selected == TEXT("Score")
				&& V->Code && V->Code->GetCursorLocation().GetLineIndex() == 0 &&
				V->Code->GetCursorLocation().GetOffset() == V->Code->GetText().ToString().Find(TEXT("MissingBonus")))) return true;
			V->NextError(1);
			FString Line;
			if (V->Code) V->Code->GetTextWidget()->GetTextLine(V->Code->GetCursorLocation().GetLineIndex(), Line);
			if (!TestTrue(TEXT("Next error opens a different method at the identifier"), V->Selected == TEXT("Total")
				&& V->Code && Line.Find(TEXT("MissingScale")) == V->Code->GetCursorLocation().GetOffset())) return true;
			if (!TestTrue(TEXT("Capture compiler results"), Actor->Capture(TEXT("errors.png")))) return true;
			V->NextError(-1);
			TestEqual(TEXT("Previous wraps back"), V->Selected, FString(TEXT("Score")));
			V->SwitchTo(SClingScriptViews::EView::Text);
			FString Fixed = Source.Replace(TEXT("MissingScale"), TEXT("2")).Replace(TEXT("MissingBonus"), TEXT("7"));
			if (FParse::Param(FCommandLine::Get(), TEXT("ClingCheckDiagnostics")))
			{
				TestTrue(TEXT("Worker emits diagnostic severity and column"), P->Raw.Contains(TEXT(": error:")));
				Fixed.ReplaceInline(TEXT("return Value * 2;"), TEXT("#pragma message(\"Check the multiplier\")\n        return Value * 2;"));
			}
			V->Code->SetText(FText::FromString(Fixed));
			TestTrue(TEXT("Editing removes outdated method badges"), V->MethodErrors.IsEmpty());
			P->Open(P->Visible[0]);
			TestTrue(TEXT("Stale jump rejected"), !P->Notice.IsEmpty());
			if (!TestTrue(TEXT("Fixed code compiles"), V->StartDocumentCompile(true))) return true;
			++Phase;
			return false;
		}
		int32 Value = 0;
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingCheckDiagnostics")))
		{
			AddInfo(TEXT("Successful diagnostics: ") + P->Raw.Left(500));
			TestTrue(TEXT("Warning survives publication"), P->Warnings >= 1 && P->Raw.Contains(TEXT("Check the multiplier")));
		}
		TestTrue(TEXT("Success clears stale rows and publishes Score(5)=12"), !P->bFailed && !P->bPending && P->bPublished &&
			P->Errors == 0 && !V->bError && Actor->Asset->GeneratedClass &&
			Actor->Asset->InvokeNamedMethod(Actor->Asset->GeneratedClass->GetDefaultObject(), TEXT("Score"), 5, Value) && Value == 12);
		// A broken class declaration never reaches Clang. The same panel must
		// open even when the user has previously closed it.
		if (auto Tab = Actor->Tabs->FindExistingLiveTab(ClingScriptResults::Compiler)) Tab->RequestCloseTab();
		V->Code->SetText(FText::FromString(Source.Replace(TEXT("GENERATED_BODY()"), TEXT("NOT_A_GENERATED_BODY()"))));
		TestTrue(TEXT("Invalid declaration handled before launch"), !V->StartDocumentCompile(true) && !V->PendingCompile &&
			P->Errors > 0 && Actor->Docked(ClingScriptResults::Compiler));
		P->Move(1);
		AddInfo(FString::Printf(TEXT("Declaration: %s. Error line %d, cursor %d"), *P->Raw.Left(150),
			V->ErrorLine, V->Code ? V->Code->GetCursorLocation().GetLineIndex() + 1 : -1));
		TestTrue(TEXT("Declaration opens full source"), V->View == SClingScriptViews::EView::Text && V->ErrorLine > 0 &&
			V->Code->GetCursorLocation().GetLineIndex() == V->ErrorLine - 1);
		return true;
	}));
	return true;
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptReferencesTest, "UECling.ScriptBlueprint.References",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptReferencesTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using namespace ClingResultsTest;
	using namespace ClingScriptReferences;

	const FString Own = TEXT("/Game/Combat/BP_ScoreRules.BP_ScoreRules");
	const FString Consumer = TEXT("/Game/Combat/BP_Consumer.BP_Consumer");
	FQuery Q{TEXT("Power"), Own, TEXT("UBP_ScoreRules"), {}, true, false};
	FResults Hits;
	const FString Code = TEXT("class UBP_ScoreRules {\nint32 Power;\nint32 First(int32 Input) { return Power + this->Power; }\n")
		TEXT("int32 Other(int32 Power) { return Power; }\nint32 Test() { int32 Power = 3; return Power; }\n")
		TEXT("void Text() { // Power\n /* Power */ const char* S = R\"x(Power)x\"; auto L = TEXT(\"Power\"); }\n")
		TEXT("int32 Again() { return power + Power; }\n};");
	FindInSource(Q, Own, Code, false, Hits);
	for (const auto& Match : Hits.Matches)
		AddInfo(FString::Printf(TEXT("Local %s %d:%d"), *Match->Member, Match->Line, Match->Column));
	if (!TestTrue(TEXT("Ignore declaration, shadowing, case, comments and strings"),
		Hits.Matches.Num() == 3 && Hits.Matches[0]->Member == TEXT("First") && Hits.Matches[1]->Line == 3 &&
		Hits.Matches[2]->Member == TEXT("Again") && Hits.Matches[2]->Line == 8)) return false;
	TestEqual(TEXT("Caret at the end of the word"), WordAt(TEXT("Rules->Power;"), 12), FString(TEXT("Power")));
	TestTrue(TEXT("Look up freshly typed members without loading imports"), DeclaresMember(Code, TEXT("Power")) &&
		DeclaresMember(Code, TEXT("First")) && !DeclaresMember(Code, TEXT("power")));
	Hits = {};
	FindInSource(Q, Own, TEXT("class UCustom { int32 Power; int32 Scale(int32 N) { return N * Power + UCustom::Power; } };"), false, Hits);
	TestTrue(TEXT("Arithmetic and explicitly qualified local members"), Hits.Matches.Num() == 2);
	const FString Import = TEXT("#include \"ScriptBlueprint/Game/Combat/BP_ScoreRules.h\"\n");
	const FString Cross = TEXT("class UBP_Consumer {\nint32 Read(UBP_ScoreRules* Target, UOther* Other) { ")
		TEXT("return Target->Power + Other->Power + Unknown->Power; }\n};");
	Hits = {};
	FindInSource(Q, Consumer, Import + Cross, false, Hits);
	TestTrue(TEXT("Known receiver, unrelated type and unresolved candidate"), Hits.Matches.Num() == 2 &&
		!Hits.Matches[0]->bPossible && Hits.Matches[1]->bPossible);
	Hits = {};
	FindInSource(Q, Consumer, Import.Replace(TEXT("/Combat/"), TEXT("/Other/")) + Cross, false, Hits);
	TestTrue(TEXT("Same asset name in a different package is not a reference"), Hits.Matches.IsEmpty());
	FindInSource(Q, TEXT("Stats.cpp"), TEXT("void Print() { Record->Power++; }"), true, Hits);
	TestTrue(TEXT("File-script match is a candidate"), Hits.Matches.Num() == 1 && Hits.Matches[0]->bFile && Hits.Matches[0]->bPossible);

	FString Token;
	const bool bRead = FParse::Value(FCommandLine::Get(), TEXT("ClingRefRead="), Token);
	const bool bWrite = !bRead && FParse::Value(FCommandLine::Get(), TEXT("ClingRefWrite="), Token);
	if (Token.IsEmpty()) Token = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8);
	if (!IsSymbol(TEXT("Token") + Token) || Token.Len() > 32) return false;
	const FString Root = TEXT("/Game/ClingRefTest_") + Token;
	const FString OwnerPath = Root / TEXT("BP_ScoreRules");
	const FString PeerPath = Root / TEXT("BP_ScoreBoard");
	auto Target = MakeShared<FWindow>();
	auto Peer = MakeShared<FWindow>();
	if (bRead)
	{
		Target->Asset.Reset(LoadObject<UClingScriptBlueprint>(nullptr, *(OwnerPath + TEXT(".BP_ScoreRules"))));
		if (!TestTrue(TEXT("Load owner alone"), Target->Asset.IsValid() && !FindPackage(nullptr, *PeerPath))) return false;
	}
	else
	{
		if (FPackageName::DoesPackageExist(OwnerPath) || FPackageName::DoesPackageExist(PeerPath)) return false;
		const FString Rules = TEXT("    UPROPERTY(EditAnywhere, BlueprintReadWrite)\n    int32 Power = 3;\n\n")
			TEXT("    UFUNCTION(BlueprintCallable)\n    int32 Score(int32 Value) { return Power + Value; }\n\n")
			TEXT("    UFUNCTION(BlueprintCallable)\n    int32 Total(int32 Value)\n    {\n        return Score(Value) + Score(Power);\n    }");
		const FString Board = TEXT("    UFUNCTION(BlueprintCallable)\n    int32 ReadScore(UBP_ScoreRules* Rules)\n    {\n")
			TEXT("        return Rules ? Rules->Score(5) : 0;\n    }");
		if (!TestTrue(TEXT("Two non-actor scripts"), Target->Create(Root, TEXT("BP_ScoreRules"), Rules, false, true)
			&& Peer->Create(Root, TEXT("BP_ScoreBoard"), Board, false, true))) return false;
		FClingScriptDocument::SetDraft(*Peer->Asset, TEXT("#include \"ScriptBlueprint") + OwnerPath + TEXT(".h\"\n") +
			FClingScriptDocument::Read(*Peer->Asset));
		FString Error;
		if (!FClingScriptDocument::Compile(*Target->Asset, Error)) { AddError(Error); return false; }
		if (bWrite)
		{
			if (!FClingScriptDocument::Compile(*Peer->Asset, Error)) { AddError(Error); return false; }
			for (auto* Script : {Target->Asset.Get(), Peer->Asset.Get()})
			{
				FSavePackageArgs Args;
				Args.TopLevelFlags = RF_Public | RF_Standalone;
				const FString File = FPackageName::LongPackageNameToFilename(Script->GetPackage()->GetName(), FPackageName::GetAssetPackageExtension());
				if (!TestTrue(TEXT("Save fresh indexed script"), !FPaths::FileExists(File) &&
					UPackage::SavePackage(Script->GetPackage(), Script, *File, Args))) return false;
			}
		}
	}
	if (!TestTrue(TEXT("Non-actor script editor"), Target->Open())) return false;
	auto V = Target->View;
	V->SwitchTo(SClingScriptViews::EView::Members);
	V->Selected = TEXT("Power");
	V->ShowSelection();
	TestTrue(TEXT("Field context menu present"), V->OpenMemberMenu().IsValid());
	const FModifierKeysState LocalKeys(true, false, false, false, true, false, false, false, false);
	V->OnPreviewKeyDown(FGeometry(), FKeyEvent(EKeys::F, LocalKeys, 0, false, 0, 0));
	auto Panel = V->ReferencePanel;
	if (!TestTrue(TEXT("Field references stay local"), Panel && !Panel->bPending && Panel->Visible.Num() == 2 &&
		Target->Docked(ClingScriptResults::References))) return false;
	Panel->Open(Panel->Visible[1]);
	TestEqual(TEXT("Jump to the right method"), V->Selected, FString(TEXT("Total")));
	V->JumpTo(0, 16);
	FSlateApplication::Get().SetKeyboardFocus(V->Code->GetTextWidget(), EFocusCause::SetDirectly);
	V->OnPreviewKeyDown(FGeometry(), FKeyEvent(EKeys::F, LocalKeys, 0, false, 0, 0));
	if (!TestTrue(TEXT("Two separate calls on one line"), Panel->Visible.Num() == 2 &&
		Panel->Visible[0]->Hit->Column != Panel->Visible[1]->Hit->Column)) return false;

	// Use real graph nodes so both reflection queries must resolve the right members.
	TStrongObjectPtr<UBlueprint> Blueprint(FKismetEditorUtilities::CreateBlueprint(UObject::StaticClass(),
		CreatePackage(*(Root / TEXT("BP_Consumer"))), TEXT("BP_Consumer"), BPTYPE_Normal));
	if (!Blueprint.IsValid()) return false;
	FAssetRegistryModule::AssetCreated(Blueprint.Get());
	auto* Graph = FBlueprintEditorUtils::FindEventGraph(Blueprint.Get());
	auto* Method = Target->Asset->GeneratedClass ? Target->Asset->GeneratedClass->FindFunctionByName(TEXT("Score")) : nullptr;
	if (!TestTrue(TEXT("Callable function and Blueprint graph"), Graph && Method)) return false;
	FGraphNodeCreator<UK2Node_CallFunction> Creator(*Graph);
	auto* Call = Creator.CreateNode();
	Call->SetFromFunction(Method);
	Creator.Finalize();
	auto* Power = FindFProperty<FProperty>(Target->Asset->GeneratedClass, TEXT("Power"));
	if (!TestNotNull(TEXT("Reflected field"), Power)) return false;
	FGraphNodeCreator<UK2Node_VariableGet> Getter(*Graph);
	auto* Read = Getter.CreateNode();
	Read->SetFromProperty(Power, false, Power->GetOwnerClass());
	Getter.Finalize();
	FGraphNodeCreator<UK2Node_VariableSet> Setter(*Graph);
	auto* Write = Setter.CreateNode();
	Write->SetFromProperty(Power, false, Power->GetOwnerClass());
	Setter.Finalize();
	FFindInBlueprintSearchManager::Get().AddOrUpdateBlueprintSearchMetadata(Blueprint.Get(),
		EAddOrUpdateBlueprintSearchMetadataFlags::ForceRecache);
	Blueprint->GetPackage()->SetDirtyFlag(false);
	const double Start = FPlatformTime::Seconds();
	const FModifierKeysState GlobalKeys(true, false, false, false, false, false, false, false, false);
	V->OnPreviewKeyDown(FGeometry(), FKeyEvent(EKeys::F12, GlobalKeys, 0, false, 0, 0));
	if (!TestTrue(TEXT("Uses Blueprint member identity"), Panel->bPending && !Panel->Request.BlueprintTerm.IsEmpty())) return false;
	AddCommand(new FFunctionLatentCommand([this, Target, Peer, Panel, Blueprint, PeerPath, bRead,
		Call, Read, Write, Start, First = -1., Deadline = Start + 120.]() mutable
	{
		if (FPlatformTime::Seconds() > Deadline) { AddError(TEXT("Project search timed out")); return true; }
		if (Panel->bPending)
		{
			if (First < 0 && Panel->Visible.ContainsByPredicate([&](const auto& Row) {
				return Row->Hit->Target == PeerPath + TEXT(".BP_ScoreBoard");
			})) First = FPlatformTime::Seconds() - Start;
			return false;
		}
		if (Panel->Request.Name == TEXT("Power"))
		{
			auto HasNode = [&](const UEdGraphNode* Node)
			{
				return Panel->Visible.ContainsByPredicate([&](const auto& Row)
				{
					return Row->Hit->Node && Row->Hit->Target == Blueprint->GetPathName() &&
						Row->Hit->Node->GetObject(Blueprint.Get()) == Node;
				});
			};
			TestTrue(TEXT("Variable Get and Set found by field, without function node"), HasNode(Read) && HasNode(Write) && !HasNode(Call));
			TestTrue(TEXT("Power also found in the unsaved consumer"), Panel->Visible.ContainsByPredicate([&](const auto& Row)
			{
				return Row->Hit->Target == Peer->Asset->GetPathName() && Row->Hit->Member == TEXT("ReadScore") && !Row->Hit->bPossible;
			}));
			AddInfo(TEXT("Variable Get/Set and unsaved peer: ") + Panel->Summary().ToString());
			return true;
		}
		if (!Panel->bIncludeBlueprints)
		{
			TestTrue(TEXT("Only the script index was queried"), Panel->Request.BlueprintTerm.IsEmpty() &&
				Panel->Request.bGlobal && Panel->Results.BlueprintProgress == INDEX_NONE);
			TestFalse(TEXT("Updated unsaved consumer supersedes the on-disk hit"),
				Panel->Visible.ContainsByPredicate([&](const auto& Row)
				{
					return Row->Hit->Node || Row->Hit->Target == Peer->Asset->GetPathName();
				}));
			TestTrue(TEXT("Still finds the two local calls"), Panel->Visible.Num() >= 2);
			if (FParse::Param(FCommandLine::Get(), TEXT("ClingRefFile")))
			{
				auto File = [](const auto& Row)
				{
					return Row->Hit->bFile && Row->Hit->bPossible && Row->Hit->Target.EndsWith(TEXT("Consumer.cpp"));
				};
				TestTrue(TEXT("Project script file found"), Panel->Visible.ContainsByPredicate(File));
				Panel->bPossible = false;
				Panel->ApplyFilter();
				TestFalse(TEXT("Hide ambiguous file matches"), Panel->Visible.ContainsByPredicate(File));
			}
			AddInfo(TEXT("Scripts only, unsaved peer removed: ") + Panel->Summary().ToString());
			Panel->bIncludeBlueprints = true;
			Panel->Find(TEXT("Power"), true);
			if (!TestTrue(TEXT("Uses reflected field identity"), Panel->bPending && !Panel->Request.BlueprintTerm.IsEmpty())) return true;
			return false;
		}
		AddInfo(FString::Printf(TEXT("Script results %.3fs, including graphs %.3fs"), First, FPlatformTime::Seconds() - Start));
		TestTrue(TEXT("Scripts available before graphs finish"), First >= 0.);
		AddInfo(Panel->Request.BlueprintTerm + TEXT(" / ") + Panel->Summary().ToString());
		ClingScriptReferences::FMatch Cross, GraphHit;
		for (const auto& Row : Panel->Visible)
		{
			AddInfo(Row->Detail);
			if (Row->Hit->Target == PeerPath + TEXT(".BP_ScoreBoard")) Cross = Row->Hit;
			if (Row->Hit->Node && Row->Hit->Target.Contains(TEXT("BP_Consumer"))) GraphHit = Row->Hit;
		}
		if (bRead) TestNull(TEXT("Indexed script still unloaded"), FindPackage(nullptr, *PeerPath));
		TestTrue(TEXT("Blueprint node found by its member"), GraphHit && GraphHit->Node->GetObject(Blueprint.Get()) == Call);
		if (!TestTrue(TEXT("Found cross-script call"), Cross && !Cross->bPossible && Cross->Member == TEXT("ReadScore"))) return true;
		TestTrue(TEXT("Capture results"), Target->Capture(TEXT("references.png")));
		const auto* ScriptRow = Panel->Visible.FindByPredicate([&](const auto& Row) { return Row->Hit == Cross; });
		if (!TestTrue(TEXT("Open clicked script"), ScriptRow && Panel->Open(*ScriptRow).IsEventHandled() && Panel->Notice.IsEmpty())) return true;
		if (bRead) Peer->Asset.Reset(FindObject<UClingScriptBlueprint>(nullptr, *(PeerPath + TEXT(".BP_ScoreBoard"))));
		if (!TestTrue(TEXT("Clicked script resolved"), Peer->Asset.IsValid() && Peer->Open())) return true;
		auto View = Peer->View;
		if (!TestTrue(TEXT("In the consumer's correct method"), View->Selected == TEXT("ReadScore") && View->Code)) return true;
		FString Line;
		auto Cursor = View->Code->GetCursorLocation();
		View->Code->GetTextWidget()->GetTextLine(Cursor.GetLineIndex(), Line);
		TestEqual(TEXT("Located the call column"), Cursor.GetOffset(), Line.Find(TEXT("Score")));
		TestTrue(TEXT("Capture jumped-to consumer"), Peer->Capture(TEXT("consumer.png")));
		if (GraphHit)
		{
			const auto* GraphRow = Panel->Visible.FindByPredicate([&](const auto& Row) { return Row->Hit == GraphHit; });
			auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
			TestTrue(TEXT("Click opens the original Blueprint graph"), GraphRow && Panel->Open(*GraphRow).IsEventHandled()
				&& Editors->FindEditorForAsset(Blueprint.Get(), false));
			Blueprint->GetPackage()->SetDirtyFlag(false);
			Editors->CloseAllEditorsForAsset(Blueprint.Get());
		}
		View->Code->SetText(FText::FromString(View->Code->GetText().ToString().Replace(TEXT("Score(5)"), TEXT("Power"))));
		if (!TestTrue(TEXT("Unsaved peer edit"), Peer->Asset->bHasMethodDraft && !Peer->Asset->MethodDraft.Contains(TEXT("Score(5)")))) return true;
		Panel->bIncludeBlueprints = false;
		Panel->Find(TEXT("Score"), true);
		return false;
	}));
	return true;
}

#endif
