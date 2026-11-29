#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"

#include "CppHighLight/CppRichTextSyntaxHighlightMarshaller.h"
#include "ClingNotebook.h"
#include "Misc/Paths.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"

namespace
{
	const FClingHighlightTokenSnapshot* FindToken(
		const TArray<FClingHighlightTokenSnapshot>& Tokens,
		const TCHAR* TokenText,
		int32 Line)
	{
		for (const FClingHighlightTokenSnapshot& Token : Tokens)
		{
			if (Token.Line == Line && Token.TokenText == TokenText)
			{
				return &Token;
			}
		}

		return nullptr;
	}

	bool ExpectTokenStyle(
		FAutomationTestBase& Test,
		const TArray<FClingHighlightTokenSnapshot>& Tokens,
		const TCHAR* Label,
		const TCHAR* TokenText,
		int32 Line,
		const TCHAR* ExpectedRunType)
	{
		const FClingHighlightTokenSnapshot* Token = FindToken(Tokens, TokenText, Line);
		if (!Test.TestNotNull(Label, Token))
		{
			return false;
		}

		Test.TestEqual(FString::Printf(TEXT("%s style"), Label), Token->RunTypeName, FString(ExpectedRunType));
		return true;
	}

	void AddPreciseToken(
		TArray<FClingSemanticToken>& Tokens,
		int32 Line,
		int32 Column,
		int32 Length,
		const TCHAR* Spelling,
		EClingSemanticSymbolKind Kind)
	{
		FClingSemanticToken Token;
		Token.Line = Line;
		Token.Column = Column;
		Token.Length = Length;
		Token.Spelling = Spelling;
		Token.Kind = Kind;
		Tokens.Add(MoveTemp(Token));
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FClingNotebookHighlightAutomationTest,
	"Cling.Highlight.NotebookSnapshotExport",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNotebookHighlightAutomationTest::RunTest(const FString& Parameters)
{
	(void)Parameters;

	UClingNotebook* Notebook = NewObject<UClingNotebook>();
	if (!TestNotNull(TEXT("Notebook should be created"), Notebook))
	{
		return false;
	}

	Notebook->Cells.AddDefaulted();
	Notebook->SelectedCellIndex = 0;
	Notebook->Cells[0].Content = TEXT("MyNs::MyType value;\nDoWork(value);\n");
	Notebook->Cells[0].CompilationState = EClingCellCompilationState::Idle;
	Notebook->SemanticInfoProvider.ClearTestingState();

	TMap<FString, EClingSemanticSymbolKind> SymbolKinds;
	SymbolKinds.Add(TEXT("MyNs"), EClingSemanticSymbolKind::Namespace);
	SymbolKinds.Add(TEXT("MyType"), EClingSemanticSymbolKind::Class);
	SymbolKinds.Add(TEXT("value"), EClingSemanticSymbolKind::Variable);
	SymbolKinds.Add(TEXT("DoWork"), EClingSemanticSymbolKind::Function);
	Notebook->SemanticInfoProvider.SetSymbolKindsForTesting(SymbolKinds);

	TArray<FClingHighlightTokenSnapshot> DraftTokens;
	FCppRichTextSyntaxHighlightMarshaller::BuildHighlightSnapshot(
		Notebook->Cells[0].Content,
		FSyntaxTextStyle::GetSyntaxTextStyle(),
		Notebook->GetUsableSemanticInfoProvider(),
		DraftTokens,
		nullptr,
		Notebook->Cells[0].CompilationState == EClingCellCompilationState::Completed);

	const FClingHighlightTokenSnapshot* DraftNamespace = FindToken(DraftTokens, TEXT("MyNs"), 1);
	const FClingHighlightTokenSnapshot* DraftClass = FindToken(DraftTokens, TEXT("MyType"), 1);
	const FClingHighlightTokenSnapshot* DraftVariable = FindToken(DraftTokens, TEXT("value"), 1);
	const FClingHighlightTokenSnapshot* DraftFunction = FindToken(DraftTokens, TEXT("DoWork"), 2);

	if (!TestNotNull(TEXT("Draft namespace token found"), DraftNamespace)
		|| !TestNotNull(TEXT("Draft class token found"), DraftClass)
		|| !TestNotNull(TEXT("Draft variable token found"), DraftVariable)
		|| !TestNotNull(TEXT("Draft function token found"), DraftFunction))
	{
		return false;
	}

	TestEqual(TEXT("Draft namespace style"), DraftNamespace->RunTypeName, FString(TEXT("SyntaxHighlight.CPP.Namespace")));
	TestEqual(TEXT("Draft class style"), DraftClass->RunTypeName, FString(TEXT("SyntaxHighlight.CPP.Class")));
	TestEqual(TEXT("Draft variable style"), DraftVariable->RunTypeName, FString(TEXT("SyntaxHighlight.CPP.Var")));
	TestEqual(TEXT("Draft function style"), DraftFunction->RunTypeName, FString(TEXT("SyntaxHighlight.CPP.Function")));

	Notebook->Cells[0].CompilationState = EClingCellCompilationState::Completed;
	TArray<FClingSemanticToken> PreciseTokens;
	AddPreciseToken(PreciseTokens, 1, 1, 4, TEXT("MyNs"), EClingSemanticSymbolKind::Namespace);
	AddPreciseToken(PreciseTokens, 1, 7, 6, TEXT("MyType"), EClingSemanticSymbolKind::Class);
	AddPreciseToken(PreciseTokens, 1, 14, 5, TEXT("value"), EClingSemanticSymbolKind::Variable);
	AddPreciseToken(PreciseTokens, 2, 1, 6, TEXT("DoWork"), EClingSemanticSymbolKind::Function);
	AddPreciseToken(PreciseTokens, 2, 8, 5, TEXT("value"), EClingSemanticSymbolKind::Variable);
	Notebook->SemanticInfoProvider.SetSemanticTokens(PreciseTokens);

	TArray<FClingHighlightTokenSnapshot> CompletedTokens;
	FCppRichTextSyntaxHighlightMarshaller::BuildHighlightSnapshot(
		Notebook->Cells[0].Content,
		FSyntaxTextStyle::GetSyntaxTextStyle(),
		Notebook->GetUsableSemanticInfoProvider(),
		CompletedTokens,
		nullptr,
		Notebook->Cells[0].CompilationState == EClingCellCompilationState::Completed);

	const FString DraftPreciseSource = TEXT("localOnly;\n");
	TArray<FClingSemanticToken> DraftPreciseTokens;
	FClingSemanticToken DraftPreciseToken;
	DraftPreciseToken.Line = 1;
	DraftPreciseToken.Column = 1;
	DraftPreciseToken.Length = 9;
	DraftPreciseToken.Spelling = TEXT("localOnly");
	DraftPreciseToken.Kind = EClingSemanticSymbolKind::Variable;
	DraftPreciseTokens.Add(DraftPreciseToken);
	Notebook->Cells[0].DraftSemanticRevision = 1;
	Notebook->Cells[0].AppliedDraftSemanticRevision = 1;
	Notebook->Cells[0].DraftSemanticParentEpoch = 0;
	Notebook->Cells[0].RuntimeCellId = FGuid::NewGuid();
	Notebook->Cells[0].DraftSemanticTokens = DraftPreciseTokens;

	TArray<FClingHighlightTokenSnapshot> DraftPreciseSnapshot;
	FCppRichTextSyntaxHighlightMarshaller::BuildHighlightSnapshot(
		DraftPreciseSource,
		FSyntaxTextStyle::GetSyntaxTextStyle(),
		Notebook->GetUsableSemanticInfoProvider(),
		DraftPreciseSnapshot,
		&Notebook->Cells[0].DraftSemanticTokens,
		false);

	const FClingHighlightTokenSnapshot* DraftPreciseVariable = FindToken(DraftPreciseSnapshot, TEXT("localOnly"), 1);
	if (!TestNotNull(TEXT("Draft precise-only token found"), DraftPreciseVariable))
	{
		return false;
	}
	TestEqual(TEXT("Draft precise-only style"), DraftPreciseVariable->RunTypeName, FString(TEXT("SyntaxHighlight.CPP.Var")));

	TArray<FClingSemanticToken> StaleApplyTokens = DraftPreciseTokens;
	Notebook->Cells[0].DraftSemanticRevision = 2;
	Notebook->Cells[0].AppliedDraftSemanticRevision = INDEX_NONE;
	Notebook->Cells[0].DraftSemanticTokens.Reset();
	Notebook->ApplyDraftSemanticHighlightResult(0, FGuid::NewGuid(), 2, 0, StaleApplyTokens);
	TestTrue(TEXT("Wrong cell id draft result is ignored"), Notebook->GetCurrentDraftSemanticTokens(0) == nullptr);

	Notebook->ApplyDraftSemanticHighlightResult(0, Notebook->Cells[0].RuntimeCellId, 1, 0, DraftPreciseTokens);
	TestTrue(TEXT("Stale revision draft result is ignored"), Notebook->GetCurrentDraftSemanticTokens(0) == nullptr);

	Notebook->ApplyDraftSemanticHighlightResult(0, Notebook->Cells[0].RuntimeCellId, 2, 0, DraftPreciseTokens);
	TestTrue(TEXT("Matching revision and cell id draft result is accepted"), Notebook->GetCurrentDraftSemanticTokens(0) != nullptr);

	Notebook->Cells[0].DraftSemanticRevision = 3;
	Notebook->Cells[0].AppliedDraftSemanticRevision = INDEX_NONE;
	Notebook->Cells[0].DraftSemanticTokens.Reset();
	const FGuid StableCellId = Notebook->Cells[0].RuntimeCellId;
	Notebook->AddNewCell();
	Notebook->ApplyDraftSemanticHighlightResult(0, StableCellId, 3, 0, DraftPreciseTokens);
	TestTrue(TEXT("Old parent epoch draft result is ignored after structural change"), Notebook->GetCurrentDraftSemanticTokens(0) == nullptr);

	const FString OutputDir = FPaths::ProjectSavedDir() / TEXT("ClingTests");
	IFileManager::Get().MakeDirectory(*OutputDir, true);
	const FString DraftOutputPath = OutputDir / TEXT("NotebookHighlightDraftSnapshot.txt");
	const FString CompletedOutputPath = OutputDir / TEXT("NotebookHighlightCompletedSnapshot.txt");
	const FString DraftSerialized = FCppRichTextSyntaxHighlightMarshaller::SerializeHighlightSnapshot(DraftTokens);
	const FString CompletedSerialized = FCppRichTextSyntaxHighlightMarshaller::SerializeHighlightSnapshot(CompletedTokens);

	TestTrue(TEXT("Draft snapshot contains namespace token"), DraftSerialized.Contains(TEXT("1\t1\t4\tSyntaxHighlight.CPP.Namespace\tMyNs")));
	TestTrue(TEXT("Completed snapshot contains function token"), CompletedSerialized.Contains(TEXT("2\t1\t6\tSyntaxHighlight.CPP.Function\tDoWork")));

	TestTrue(TEXT("Draft snapshot exported"), FCppRichTextSyntaxHighlightMarshaller::ExportHighlightSnapshotToFile(DraftTokens, DraftOutputPath));
	TestTrue(TEXT("Completed snapshot exported"), FCppRichTextSyntaxHighlightMarshaller::ExportHighlightSnapshotToFile(CompletedTokens, CompletedOutputPath));
	TestTrue(TEXT("Draft snapshot file exists"), IFileManager::Get().FileExists(*DraftOutputPath));
	TestTrue(TEXT("Completed snapshot file exists"), IFileManager::Get().FileExists(*CompletedOutputPath));

	FString ExportedCompletedSnapshot;
	TestTrue(TEXT("Completed snapshot can be loaded"), FFileHelper::LoadFileToString(ExportedCompletedSnapshot, *CompletedOutputPath));
	TestEqual(TEXT("Completed snapshot file matches serialized output"), ExportedCompletedSnapshot, CompletedSerialized);

	Notebook->SemanticInfoProvider.ClearTestingState();
	Notebook->SemanticInfoProvider.SetSemanticTokens({});
	Notebook->Cells[0].DraftSemanticTokens.Reset();
	Notebook->Cells[0].Content =
		TEXT("namespace LocalNs {\n")
		TEXT("class Widget {\n")
		TEXT("public:\n")
		TEXT("    int Value;\n")
		TEXT("    int GetValue() const { return Value; }\n")
		TEXT("};\n")
		TEXT("\n")
		TEXT("Widget BuildWidget()\n")
		TEXT("{\n")
		TEXT("    Widget Local;\n")
		TEXT("    Local.Value = 42;\n")
		TEXT("    return Local;\n")
		TEXT("}\n")
		TEXT("}\n")
		TEXT("\n")
		TEXT("LocalNs::Widget WidgetValue = LocalNs::BuildWidget();\n")
		TEXT("int Result = WidgetValue.GetValue();\n");

	TMap<FString, EClingSemanticSymbolKind> ComplexSymbolKinds;
	ComplexSymbolKinds.Add(TEXT("LocalNs"), EClingSemanticSymbolKind::Namespace);
	ComplexSymbolKinds.Add(TEXT("Widget"), EClingSemanticSymbolKind::Class);
	ComplexSymbolKinds.Add(TEXT("Value"), EClingSemanticSymbolKind::Variable);
	ComplexSymbolKinds.Add(TEXT("GetValue"), EClingSemanticSymbolKind::Function);
	ComplexSymbolKinds.Add(TEXT("BuildWidget"), EClingSemanticSymbolKind::Function);
	ComplexSymbolKinds.Add(TEXT("WidgetValue"), EClingSemanticSymbolKind::Variable);
	ComplexSymbolKinds.Add(TEXT("Result"), EClingSemanticSymbolKind::Variable);
	Notebook->SemanticInfoProvider.SetSymbolKindsForTesting(ComplexSymbolKinds);

	Notebook->Cells[0].CompilationState = EClingCellCompilationState::Idle;
	TArray<FClingHighlightTokenSnapshot> ComplexDraftTokens;
	FCppRichTextSyntaxHighlightMarshaller::BuildHighlightSnapshot(
		Notebook->Cells[0].Content,
		FSyntaxTextStyle::GetSyntaxTextStyle(),
		Notebook->GetUsableSemanticInfoProvider(),
		ComplexDraftTokens,
		nullptr,
		false);

	bool bComplexDraftOk = true;
	bComplexDraftOk &= ExpectTokenStyle(*this, ComplexDraftTokens, TEXT("Complex draft namespace token"), TEXT("LocalNs"), 16, TEXT("SyntaxHighlight.CPP.Namespace"));
	bComplexDraftOk &= ExpectTokenStyle(*this, ComplexDraftTokens, TEXT("Complex draft class token"), TEXT("Widget"), 2, TEXT("SyntaxHighlight.CPP.Class"));
	bComplexDraftOk &= ExpectTokenStyle(*this, ComplexDraftTokens, TEXT("Complex draft field token"), TEXT("Value"), 4, TEXT("SyntaxHighlight.CPP.Var"));
	bComplexDraftOk &= ExpectTokenStyle(*this, ComplexDraftTokens, TEXT("Complex draft builder token"), TEXT("BuildWidget"), 16, TEXT("SyntaxHighlight.CPP.Function"));
	bComplexDraftOk &= ExpectTokenStyle(*this, ComplexDraftTokens, TEXT("Complex draft variable token"), TEXT("WidgetValue"), 16, TEXT("SyntaxHighlight.CPP.Var"));
	bComplexDraftOk &= ExpectTokenStyle(*this, ComplexDraftTokens, TEXT("Complex draft result token"), TEXT("Result"), 17, TEXT("SyntaxHighlight.CPP.Var"));
	if (!bComplexDraftOk)
	{
		return false;
	}

	const FString ComplexDraftSerialized = FCppRichTextSyntaxHighlightMarshaller::SerializeHighlightSnapshot(ComplexDraftTokens);
	TestTrue(TEXT("Complex draft snapshot contains namespace token"), ComplexDraftSerialized.Contains(TEXT("16\t1\t7\tSyntaxHighlight.CPP.Namespace\tLocalNs")));
	TestTrue(TEXT("Complex draft snapshot contains builder token"), ComplexDraftSerialized.Contains(TEXT("16\t40\t11\tSyntaxHighlight.CPP.Function\tBuildWidget")));

	Notebook->Cells[0].CompilationState = EClingCellCompilationState::Completed;
	TArray<FClingHighlightTokenSnapshot> ComplexCompiledFallbackTokens;
	FCppRichTextSyntaxHighlightMarshaller::BuildHighlightSnapshot(
		Notebook->Cells[0].Content,
		FSyntaxTextStyle::GetSyntaxTextStyle(),
		Notebook->GetUsableSemanticInfoProvider(),
		ComplexCompiledFallbackTokens,
		nullptr,
		true);

	const FString ComplexCompiledFallbackSerialized = FCppRichTextSyntaxHighlightMarshaller::SerializeHighlightSnapshot(ComplexCompiledFallbackTokens);
	TestEqual(
		TEXT("When precise tokens are unavailable, compiled highlight matches draft fallback"),
		ComplexCompiledFallbackSerialized,
		ComplexDraftSerialized);

	TArray<FClingSemanticToken> ComplexPreciseTokens;
	AddPreciseToken(ComplexPreciseTokens, 16, 1, 7, TEXT("LocalNs"), EClingSemanticSymbolKind::Namespace);
	AddPreciseToken(ComplexPreciseTokens, 16, 10, 6, TEXT("Widget"), EClingSemanticSymbolKind::Class);
	AddPreciseToken(ComplexPreciseTokens, 16, 17, 11, TEXT("WidgetValue"), EClingSemanticSymbolKind::Variable);
	AddPreciseToken(ComplexPreciseTokens, 16, 31, 7, TEXT("LocalNs"), EClingSemanticSymbolKind::Namespace);
	AddPreciseToken(ComplexPreciseTokens, 16, 40, 11, TEXT("BuildWidget"), EClingSemanticSymbolKind::Function);
	AddPreciseToken(ComplexPreciseTokens, 17, 5, 6, TEXT("Result"), EClingSemanticSymbolKind::Variable);
	AddPreciseToken(ComplexPreciseTokens, 17, 14, 11, TEXT("WidgetValue"), EClingSemanticSymbolKind::Variable);
	AddPreciseToken(ComplexPreciseTokens, 17, 26, 8, TEXT("GetValue"), EClingSemanticSymbolKind::Function);
	Notebook->SemanticInfoProvider.SetSemanticTokens(ComplexPreciseTokens);

	TArray<FClingHighlightTokenSnapshot> ComplexCompiledPreciseTokens;
	FCppRichTextSyntaxHighlightMarshaller::BuildHighlightSnapshot(
		Notebook->Cells[0].Content,
		FSyntaxTextStyle::GetSyntaxTextStyle(),
		Notebook->GetUsableSemanticInfoProvider(),
		ComplexCompiledPreciseTokens,
		nullptr,
		true);

	bool bComplexCompiledPreciseOk = true;
	bComplexCompiledPreciseOk &= ExpectTokenStyle(*this, ComplexCompiledPreciseTokens, TEXT("Complex compiled precise namespace token"), TEXT("LocalNs"), 16, TEXT("SyntaxHighlight.CPP.Namespace"));
	bComplexCompiledPreciseOk &= ExpectTokenStyle(*this, ComplexCompiledPreciseTokens, TEXT("Complex compiled precise class token"), TEXT("Widget"), 16, TEXT("SyntaxHighlight.CPP.Class"));
	bComplexCompiledPreciseOk &= ExpectTokenStyle(*this, ComplexCompiledPreciseTokens, TEXT("Complex compiled precise variable token"), TEXT("WidgetValue"), 16, TEXT("SyntaxHighlight.CPP.Var"));
	bComplexCompiledPreciseOk &= ExpectTokenStyle(*this, ComplexCompiledPreciseTokens, TEXT("Complex compiled precise builder token"), TEXT("BuildWidget"), 16, TEXT("SyntaxHighlight.CPP.Function"));
	if (!bComplexCompiledPreciseOk)
	{
		return false;
	}

	const FString ComplexCompiledPreciseSerialized = FCppRichTextSyntaxHighlightMarshaller::SerializeHighlightSnapshot(ComplexCompiledPreciseTokens);
	TestTrue(TEXT("Complex compiled precise snapshot contains namespace token"), ComplexCompiledPreciseSerialized.Contains(TEXT("16\t1\t7\tSyntaxHighlight.CPP.Namespace\tLocalNs")));
	TestTrue(TEXT("Complex compiled precise snapshot contains builder token"), ComplexCompiledPreciseSerialized.Contains(TEXT("16\t40\t11\tSyntaxHighlight.CPP.Function\tBuildWidget")));

	const FString ComplexDraftOutputPath = OutputDir / TEXT("NotebookHighlightComplexDraftSnapshot.txt");
	const FString ComplexCompiledFallbackOutputPath = OutputDir / TEXT("NotebookHighlightComplexCompiledFallbackSnapshot.txt");
	const FString ComplexCompiledPreciseOutputPath = OutputDir / TEXT("NotebookHighlightComplexCompiledPreciseSnapshot.txt");
	TestTrue(TEXT("Complex draft snapshot exported"), FCppRichTextSyntaxHighlightMarshaller::ExportHighlightSnapshotToFile(ComplexDraftTokens, ComplexDraftOutputPath));
	TestTrue(TEXT("Complex compiled fallback snapshot exported"), FCppRichTextSyntaxHighlightMarshaller::ExportHighlightSnapshotToFile(ComplexCompiledFallbackTokens, ComplexCompiledFallbackOutputPath));
	TestTrue(TEXT("Complex compiled precise snapshot exported"), FCppRichTextSyntaxHighlightMarshaller::ExportHighlightSnapshotToFile(ComplexCompiledPreciseTokens, ComplexCompiledPreciseOutputPath));

	Notebook->SemanticInfoProvider.ClearTestingState();

	return true;
}

#endif
