#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "SlateWidgets/ClingCodeEditor.h"
#include "Asset/ClingCppEditorHost.h"
#include "Asset/ClingScriptBlueprintEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Editor.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Asset/SClingScriptViews.h"
#include "Asset/ClingTypedScriptAsset.h"
#include "Asset/ClingTypedScriptEditor.h"
#include "ClingScriptBlueprint.h"
#include "Asset/ClingViewTestUtils.h"
#include "ClingNotebook.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "IDetailsView.h"
#include "IDetailTreeNode.h"
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
#include "IPropertyRowGenerator.h"
#endif
#include "K2Node_ExecuteCppScript.h"
#include "Layout/Children.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/ScopeExit.h"
#include "PropertyEditorModule.h"
#include "Repl/SNumericNotebook.h"
#include "UObject/StrongObjectPtr.h"
#include "Widgets/Layout/SSplitter.h"

namespace ClingEditorTest
{
	void Collect(const TSharedRef<SWidget>& Root, TArray<TSharedPtr<SClingCodeEditor>>& Out)
	{
		if (Root->GetType() == TEXT("SClingCodeEditor"))
		{
			Out.Add(StaticCastSharedRef<SClingCodeEditor>(Root));
			return;
		}
		if (auto* Children = Root->GetChildren())
			for (int32 Index = 0; Index < Children->Num(); ++Index) Collect(Children->GetChildAt(Index), Out);
	}

	// Details virtualizes its rows. NullRHI may not paint the list at all.
	// Inspect the same generated value widgets independently of the viewport.
	void CollectProperties(const TArray<TSharedRef<IDetailTreeNode>>& Nodes, TArray<TSharedPtr<SClingCodeEditor>>& Out)
	{
		for (const auto& Node : Nodes)
		{
			const FName Name = Node->GetNodeName();
			if (Name == TEXT("Includes") || Name == TEXT("Snippet") || Name == TEXT("Code"))
			{
				const FNodeWidgets Row = Node->CreateNodeWidgets();
				if (Row.ValueWidget) Collect(Row.ValueWidget.ToSharedRef(), Out);
			}
			TArray<TSharedRef<IDetailTreeNode>> Children;
			Node->GetChildren(Children);
			CollectProperties(Children, Out);
		}
	}

	bool Locked(const TSharedPtr<SClingCodeEditor>& View)
	{
		// These widgets can be inspected before Slate's next prepass.
		auto Text = View->GetTextWidget();
		Text->UpdateAllAttributes();
		return Text->IsTextReadOnly();
	}

	bool Hosted(const TSharedPtr<SClingCodeEditor>& View)
	{
		return View->GetHosted().IsValid() && View->GetHosted()->GetWidget()->GetType() == TEXT("SCppEditor");
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingFileCodeTest, "UECling.CodeView.FileScript",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingFileCodeTest::RunTest(const FString&)
{
	FString File;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingCodeTestFile="), File))
	{
		AddInfo(TEXT("Pass -ClingCodeTestFile=Scripts/...cpp for a read-only check of an existing script."));
		return true;
	}
	const FString Path = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), File);
	if (!TestTrue(TEXT("Project C++ fixture"), FPaths::IsUnderDirectory(Path, FPaths::ProjectDir() / TEXT("Scripts"))
		&& File.EndsWith(TEXT(".cpp")) && FPaths::FileExists(Path))) return false;
	TStrongObjectPtr<UClingTypedScriptAsset> Asset(NewObject<UClingTypedScriptAsset>(GetTransientPackage(), NAME_None, RF_Transient));
	Asset->ImplementationPaths.Add(File);
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!TestTrue(TEXT("Open file asset"), Editors->OpenEditorForAsset(Asset.Get(), EToolkitMode::Standalone, nullptr, false))) return false;
	ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(Asset.Get()); };
	auto* Instance = Editors->FindEditorForAsset(Asset.Get(), false);
	if (!TestTrue(TEXT("Script file toolkit"), Instance && Instance->GetEditorName() == TEXT("ClingTypedScriptEditor"))) return false;
	auto& Ed = static_cast<FClingTypedScriptEditor*>(Instance)->GetSourcePane();
	if (!TestTrue(TEXT("File source shown"), Ed.SourceEditor && !Ed.SourceEditor->GetText().IsEmpty())) return false;
	const bool bExpected = FParse::Param(FCommandLine::Get(), TEXT("UEClingTestCppEditor"));
	TestEqual(TEXT("File provider"), Ed.CppEditor.IsValid(), bExpected);
	if (Ed.CppEditor) TestTrue(TEXT("UECppEditor owns the active file widget"), Ed.CppEditor->GetTextWidget() == Ed.SourceEditor);
	FString Directory;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingCodeScreenshots="), Directory))
	{
		auto Window = FSlateApplication::Get().FindWidgetWindow(Ed.SourceEditor.ToSharedRef());
		TestTrue(TEXT("Script file screenshot"), Window && ClingViewTest::Capture(Window->GetContent(), Directory, TEXT("file.png")));
	}
	TestFalse(TEXT("No changes on open"), Ed.HasSourceEdits());
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingEmbeddedCodeTest, "UECling.CodeView.Notebook",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingEmbeddedCodeTest::RunTest(const FString&)
{
	using namespace ClingEditorTest;
	FString Expected;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingExpectedCodeView="), Expected))
	{
		AddInfo(TEXT("Pass -ClingExpectedCodeView=basic or hosted to check the real Slate controls."));
		return true;
	}
	TStrongObjectPtr<UClingNotebook> Book(NewObject<UClingNotebook>(GetTransientPackage(), NAME_None, RF_Transient));
	Book->bShowCodeInline = true;
	Book->Cells.SetNum(3);
	for (auto& Cell : Book->Cells) Cell.CellId = FGuid::NewGuid();
	Book->Cells[0].Content = TEXT("int32 Base = 7;");
	Book->Cells[0].CompilationState = EClingCellCompilationState::Completed;
	Book->Cells[1].Content = TEXT("int32 Bonus = 2;");
	Book->Cells[1].bStandaloneWorker = true;
	Book->Cells[2].Content = TEXT("int32 Evaluate(int32 Value)\n{\n\treturn Base + Value;\n}");
	Book->SetSelectedCell(2);
	auto Cells = SNew(SVerticalBox);
	for (int32 I = 0; I < Book->Cells.Num(); ++I)
	{
		Cells->AddSlot().AutoHeight().Padding(4)[SNew(SClingNotebookCell)
			.NotebookAsset(Book.Get()).CellData(&Book->Cells[I]).CellIndex(I).IsSelected(I == 2)];
	}
	auto Details = SNew(SClingNotebookDetailsPanel).NotebookAsset(Book.Get());
	auto View = SNew(SSplitter) + SSplitter::Slot()[Cells] + SSplitter::Slot()[Details];
	TArray<TSharedPtr<SClingCodeEditor>> Editors;
	Collect(View, Editors);
	if (!TestEqual(TEXT("Three cells and one detail editor"), Editors.Num(), 4)) return false;
	for (const auto& Editor : Editors)
	{
		if (!TestEqual(TEXT("Actual Slate implementation"), Hosted(Editor), Expected == TEXT("hosted"))) return false;
		TestTrue(TEXT("No language session until focus"), !Editor->GetHosted() || !Editor->GetHosted()->IsLanguageServerReady());
	}
	AddInfo(FString::Printf(TEXT("Notebook controls = 4, expected = %s"), *Expected));
	TestTrue(TEXT("Committed cell locked"), Locked(Editors[0]));
	TestFalse(TEXT("Pending cell editable"), Locked(Editors[2]));
	TestEqual(TEXT("Selected cell content"), Editors[3]->GetText().ToString(), Book->Cells[2].Content);
	FString Directory;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingCodeScreenshots="), Directory))
	{
		auto Window = SNew(SWindow).ClientSize(FVector2D(1340, 850))[View];
		FSlateApplication::Get().AddWindow(Window);
		const bool bSaved = ClingViewTest::Capture(View, Directory, TEXT("notebook.png"));
		Window->RequestDestroyWindow();
		TestTrue(TEXT("Notebook screenshot"), bSaved);
	}
	const FString Changed = TEXT("int32 Evaluate(int32 Value) { return Base * Value; }");
	Editors[2]->SetText(FText::FromString(Changed));
	TestEqual(TEXT("Inline editor updates the selected cell"), Book->Cells[2].Content, Changed);
	Editors[3]->Tick(FGeometry(), 0., 0.f);
	if (Hosted(Editors[3])) TestEqual(TEXT("Detail reflects the same edit"), Editors[3]->GetText().ToString(), Changed);
	Editors[3]->SetText(FText::FromString(TEXT("int32 Result = Base;")));
	TestEqual(TEXT("Detail updates the selected cell"), Book->Cells[2].Content, FString(TEXT("int32 Result = Base;")));
	Book->Cells[2].CompilationState = EClingCellCompilationState::Completed;
	TestTrue(TEXT("Lock follows compilation"), Locked(Editors[2]));
	TestTrue(TEXT("Detail follows compilation"), Locked(Editors[3]));
	TestFalse(TEXT("Standalone stays editable"), Locked(Editors[1]));
	Book->SetSelectedCell(0);
	Editors.Reset();
	Collect(Details, Editors);
	if (!TestEqual(TEXT("Only current cell in detail view"), Editors.Num(), 1)) return false;
	TestEqual(TEXT("Detail switches to previous cell"), Editors[0]->GetText().ToString(), Book->Cells[0].Content);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingSnippetCodeTest, "UECling.CodeView.BlueprintNode",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingSnippetCodeTest::RunTest(const FString&)
{
	using namespace ClingEditorTest;
	FString Expected;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingExpectedCodeView="), Expected)) return true;
	TStrongObjectPtr<UEdGraph> Graph(NewObject<UEdGraph>(GetTransientPackage(), NAME_None, RF_Transient));
	Graph->Schema = UEdGraphSchema_K2::StaticClass();
	UK2Node_ExecuteCppScript* Node = NewObject<UK2Node_ExecuteCppScript>(Graph.Get(), NAME_None, RF_Transient | RF_Transactional);
	Graph->AddNode(Node, false, false);
	Node->CreateNewGuid();
	Node->Includes = TEXT("#include \"CoreMinimal.h\"");
	Node->Snippet = TEXT("int32 Result = 42;");
	FDetailsViewArgs Args;
	Args.bAllowSearch = false;
	Args.bUpdatesFromSelection = false;
	Args.bHideSelectionTip = true;
	auto Details = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor").CreateDetailView(Args);
	Details->SetObject(Node, true);
	auto Window = SNew(SWindow).ClientSize(FVector2D(1340, 850))[Details];
	auto& Slate = FSlateApplication::Get();
	Slate.AddWindow(Window);
	ON_SCOPE_EXIT { Details->SetObject(nullptr); Window->RequestDestroyWindow(); };
	Slate.ForceRedrawWindow(Window);
	Slate.ForceRedrawWindow(Window);
	TArray<TSharedPtr<SClingCodeEditor>> Editors;
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
	// 5.8 doesn't expose the live detail tree. Build the same custom rows
	// against the actual node, keeping their property handles alive.
	auto Rows = FModuleManager::GetModuleChecked<FPropertyEditorModule>("PropertyEditor")
		.CreatePropertyRowGenerator(FPropertyRowGeneratorArgs{});
	Rows->SetObjects({Node});
	CollectProperties(Rows->GetRootTreeNodes(), Editors);
#else
	CollectProperties(Details->GetRootTreeNodes(), Editors);
#endif
	if (!TestEqual(TEXT("One include editor and one snippet editor"), Editors.Num(), 2)) return false;
	if (Editors[0]->GetText().ToString() == Node->Snippet) Editors.Swap(0, 1);
	for (const auto& Editor : Editors) TestEqual(TEXT("Node editor provider"), Hosted(Editor), Expected == TEXT("hosted"));
	TestEqual(TEXT("Includes property"), Editors[0]->GetText().ToString(), Node->Includes);
	TestEqual(TEXT("Snippet property"), Editors[1]->GetText().ToString(), Node->Snippet);
	FString Directory;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingCodeScreenshots="), Directory))
		TestTrue(TEXT("Node screenshot"), ClingViewTest::Capture(Details, Directory, TEXT("node.png")));
	Editors[1]->SetText(FText::FromString(TEXT("int32 Result = 84;")));
	TestEqual(TEXT("Edits reach the actual compiled field"), Node->Snippet, FString(TEXT("int32 Result = 84;")));
	TestEqual(TEXT("Includes unmodified"), Node->Includes, FString(TEXT("#include \"CoreMinimal.h\"")));
	TestTrue(TEXT("No duplicate storage"), Node->Code.Code.IsEmpty());
	Node->bFileOpenedInIDE = true;
	TestTrue(TEXT("Editing in the IDE locks both controls"), Locked(Editors[0])
		&& Locked(Editors[1]));
	Node->bFileOpenedInIDE = false;
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingLegacyCodeTest, "UECling.CodeView.LegacyScript",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingLegacyCodeTest::RunTest(const FString&)
{
	FString Expected;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingExpectedCodeView="), Expected)) return true;
	auto* Factory = UClingScriptBlueprintFactory::ForInlineDocument();
	const FName Name(*(TEXT("BP_LegacyView_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12)));
	auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		GetTransientPackage(), Name, RF_Transient | RF_Transactional, nullptr, GWarn));
	if (!TestNotNull(TEXT("Transient legacy asset"), BP)) return false;
	BP->bNativeMethod = false;
	BP->SourceCode = TEXT("int32 OldEntry() { return 21; }");
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!TestTrue(TEXT("Open full-source asset"), Editors->OpenEditorForAsset(BP))) return false;
	ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(BP); };
	auto* Instance = Editors->FindEditorForAsset(BP, false);
	if (!TestTrue(TEXT("Asset toolkit"), Instance && Instance->GetEditorName() == TEXT("ClingScriptBlueprintEditor"))) return false;
	const auto Code = static_cast<FClingScriptBlueprintEditor*>(Instance)->SourceEditor;
	if (!TestTrue(TEXT("Full-source widget"), Code.IsValid())) return false;
	TestEqual(TEXT("Full-source backend"), ClingEditorTest::Hosted(Code), Expected == TEXT("hosted"));
	TestEqual(TEXT("Existing source"), Code->GetText().ToString(), BP->SourceCode);
	const FString NewSource = TEXT("int32 OldEntry() { return 42; }");
	Code->SetText(FText::FromString(NewSource));
	TestEqual(TEXT("Edit published to legacy source only"), BP->SourceCode, NewSource);
	TestFalse(TEXT("Does not convert asset"), BP->bNativeMethod || BP->bHasMethodDraft);
	return !HasAnyErrors();
}

// Use an unsaved asset to verify an actual hosted definition in the hidden part
// of the class, including mapping the location back to the source editor.
class FClingFragmentNavigation final : public IAutomationLatentCommand
{
public:
	FClingFragmentNavigation(FAutomationTestBase& InTest, UClingScriptBlueprint* InAsset)
		: Test(InTest), Asset(InAsset), Original(InAsset->SourceCode), Views(SNew(SClingScriptViews, InAsset))
	{
		if (!Views->Code || !Views->Code->GetHosted()) return;
		Editor = Views->Code->GetHosted();
		Views->Code->GoTo(FTextLocation(0, 9));
		Editor->GoToDefinition();
	}

	bool Update() override
	{
		if (!Editor)
		{
			Test.AddError(TEXT("No fragment provider for method navigation."));
			return true;
		}
		const double Now = FPlatformTime::Seconds();
		if (Views->View == SClingScriptViews::EView::Text)
		{
			const auto Cursor = Views->Code->GetCursorLocation();
			FString Line;
			Views->Code->GetTextWidget()->GetTextLine(Cursor.GetLineIndex(), Line);
			Test.AddInfo(FString::Printf(TEXT("F12 from Evaluate -> line %d column %d: %s"),
				Cursor.GetLineIndex() + 1, Cursor.GetOffset() + 1, *Line));
			Test.TestTrue(TEXT("F12 selects the actual method declaration"),
				Line.Find(TEXT("ApplyBonus(")) == Cursor.GetOffset());
			Test.TestTrue(TEXT("Navigation never edits the asset"), !Asset->bHasMethodDraft && Asset->SourceCode == Original);
			return true;
		}
		if (Now > Deadline)
		{
			Test.AddError(TEXT("F12 did not reach the other method. ") + Editor->GetServerStatus().ToString());
			return true;
		}
		Editor->TickLanguageServerForAutomation();
		return false;
	}

private:
	FAutomationTestBase& Test;
	TStrongObjectPtr<UClingScriptBlueprint> Asset;
	FString Original;
	TSharedRef<SClingScriptViews> Views;
	TSharedPtr<IHostedCppEditor> Editor;
	double Deadline = FPlatformTime::Seconds() + 60.;
};

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingFragmentNavigationTest, "UECling.CodeView.MethodNavigation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingFragmentNavigationTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingTestFragmentNavigation")))
	{
		AddInfo(TEXT("Use -ClingTestFragmentNavigation with UECppEditor with a language service to test live method navigation."));
		return true;
	}
	auto* Factory = UClingScriptBlueprintFactory::ForInlineDocument();
	const FName Name(*(TEXT("BP_CodeView_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12)));
	auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		GetTransientPackage(), Name, RF_Transient | RF_Transactional, nullptr, GWarn));
	if (!TestNotNull(TEXT("Transient Script Blueprint"), BP)) return false;
	BP->MethodDocument.Reset(); // Exercise legacy projection with a second method.
	BP->SourceCode = TEXT("return ApplyBonus(Value);");
	FClingScriptDocument Doc;
	FString Error;
	if (!TestTrue(TEXT("Script source parses"), FClingScriptDocument::Parse(*BP, FClingScriptDocument::Read(*BP), Doc, Error)))
		return false;
	BP->MethodDocument = Doc.AppendMethod(TEXT("int32 ApplyBonus(int32 Value)"));
	FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FClingFragmentNavigation>(*this, BP));
	return true;
}
#endif
