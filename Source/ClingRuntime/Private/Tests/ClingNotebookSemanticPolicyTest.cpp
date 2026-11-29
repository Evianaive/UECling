#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "HAL/PlatformMisc.h"

#include "ClingNotebookSemanticPolicy.h"
#include "ClingSetting.h"

using namespace ClingNotebookSemanticPolicy;

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FClingNotebookSemanticPolicyAutomationTest,
	"Cling.Runtime.NotebookSemanticPolicy",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNotebookSemanticPolicyAutomationTest::RunTest(const FString& Parameters)
{
	(void)Parameters;

	FClingNotebookCellData CellData;
	CellData.Content = TEXT("int Value = 42;\n");
	CellData.DraftSemanticRevision = 3;
	CellData.AppliedDraftSemanticRevision = 3;
	CellData.bDraftSemanticRequestPending = false;
	CellData.DraftSemanticParentEpoch = 5;
	CellData.RuntimeCellId.Invalidate();

	FClingSemanticToken ExistingToken;
	ExistingToken.Line = 1;
	ExistingToken.Column = 5;
	ExistingToken.Length = 5;
	ExistingToken.Spelling = TEXT("Value");
	ExistingToken.Kind = EClingSemanticSymbolKind::Variable;
	CellData.DraftSemanticTokens.Add(ExistingToken);

	FDraftSemanticRequest Request;
	TestTrue(
		TEXT("Preparing a non-empty draft request succeeds"),
		PrepareDraftSemanticRequest(CellData, 9, Request));
	TestEqual(TEXT("Draft revision increments"), CellData.DraftSemanticRevision, 4);
	TestEqual(TEXT("Applied revision resets"), CellData.AppliedDraftSemanticRevision, INDEX_NONE);
	TestTrue(TEXT("Draft request is marked pending"), CellData.bDraftSemanticRequestPending);
	TestEqual(TEXT("Draft parent epoch is updated"), CellData.DraftSemanticParentEpoch, 9);
	TestTrue(TEXT("Draft tokens are cleared while request is pending"), CellData.DraftSemanticTokens.IsEmpty());
	TestTrue(TEXT("Draft request assigns a runtime cell id"), Request.CellId.IsValid());
	TestEqual(TEXT("Draft request copies current code"), Request.Code, FString(TEXT("int Value = 42;\n")));
	TestEqual(TEXT("Draft request records revision"), Request.Revision, 4);
	TestEqual(TEXT("Draft request records parent epoch"), Request.ParentEpoch, 9);

	FClingNotebookCellData EmptyCell;
	EmptyCell.Content = TEXT("   \n\t");
	FDraftSemanticRequest EmptyRequest;
	TestFalse(
		TEXT("Whitespace-only draft request is skipped"),
		PrepareDraftSemanticRequest(EmptyCell, 3, EmptyRequest));
	TestFalse(TEXT("Whitespace-only request clears pending flag"), EmptyCell.bDraftSemanticRequestPending);

	TArray<FClingSemanticToken> IncomingTokens;
	FClingSemanticToken IncomingToken;
	IncomingToken.Line = 1;
	IncomingToken.Column = 1;
	IncomingToken.Length = 5;
	IncomingToken.Spelling = TEXT("Value");
	IncomingToken.Kind = EClingSemanticSymbolKind::Variable;
	IncomingTokens.Add(IncomingToken);

	TestFalse(
		TEXT("Wrong cell id is rejected"),
		TryApplyDraftSemanticResult(CellData, 9, FGuid::NewGuid(), Request.Revision, Request.ParentEpoch, TArray<FClingSemanticToken>(IncomingTokens)));
	TestFalse(
		TEXT("Stale revision is rejected"),
		TryApplyDraftSemanticResult(CellData, 9, Request.CellId, Request.Revision - 1, Request.ParentEpoch, TArray<FClingSemanticToken>(IncomingTokens)));
	TestFalse(
		TEXT("Old parent epoch is rejected"),
		TryApplyDraftSemanticResult(CellData, 10, Request.CellId, Request.Revision, Request.ParentEpoch, TArray<FClingSemanticToken>(IncomingTokens)));

	TestTrue(
		TEXT("Matching draft result is accepted"),
		TryApplyDraftSemanticResult(CellData, 9, Request.CellId, Request.Revision, Request.ParentEpoch, TArray<FClingSemanticToken>(IncomingTokens)));
	TestEqual(TEXT("Applied revision is recorded"), CellData.AppliedDraftSemanticRevision, Request.Revision);
	TestFalse(TEXT("Accepted draft result clears pending flag"), CellData.bDraftSemanticRequestPending);
	TestEqual(TEXT("Accepted draft result preserves epoch"), CellData.DraftSemanticParentEpoch, Request.ParentEpoch);
	TestTrue(TEXT("Accepted draft result stores tokens"), CellData.DraftSemanticTokens.Num() == 1);
	TestTrue(TEXT("Current token visibility check succeeds"), HasCurrentDraftSemanticTokens(CellData, 9));
	TestFalse(TEXT("Current token visibility check rejects different epoch"), HasCurrentDraftSemanticTokens(CellData, 10));

	TestFalse(
		TEXT("Draft precise semantic tokens are currently disabled"),
		ShouldRunPreciseSemanticTokens(EPreciseSemanticPhase::Draft, TEXT("Value")));
	TestFalse(
		TEXT("Compile-complete precise semantic tokens require explicit opt-in marker/env"),
		ShouldRunPreciseSemanticTokens(EPreciseSemanticPhase::CompileComplete, TEXT("Value")));
	TestFalse(
		TEXT("Compile-complete precise semantic tokens remain disabled with marker when stage is not enabled"),
		ShouldRunPreciseSemanticTokens(EPreciseSemanticPhase::CompileComplete, TEXT("// UECLING_AST_HIGHLIGHT\nint Value = 42;")));

	const FString PreviousStage = FPlatformMisc::GetEnvironmentVariable(TEXT("CLING_AST_PRECISE_STAGE"));
	const FString PreviousEnable = FPlatformMisc::GetEnvironmentVariable(TEXT("CLING_AST_PRECISE_ENABLE"));
	UClingSetting* Setting = GetMutableDefault<UClingSetting>();
	const int32 PreviousStageOverride = Setting ? Setting->NotebookPreciseSemanticStageOverride : -1;
	if (Setting)
	{
		Setting->NotebookPreciseSemanticStageOverride = -1;
	}
	FPlatformMisc::SetEnvironmentVar(TEXT("CLING_AST_PRECISE_ENABLE"), TEXT("1"));
	FPlatformMisc::SetEnvironmentVar(TEXT("CLING_AST_PRECISE_STAGE"), TEXT("1"));

	TestTrue(
		TEXT("Stage 1 allows simple compile-complete precise case with explicit marker/env"),
		ShouldRunPreciseSemanticTokens(EPreciseSemanticPhase::CompileComplete, TEXT("// UECLING_AST_HIGHLIGHT\nint Value = 42;\nValue = Value + 1;")));
	TestTrue(
		TEXT("Stage 1 now allows include-based notebook code"),
		ShouldRunPreciseSemanticTokens(EPreciseSemanticPhase::CompileComplete, TEXT("// UECLING_AST_HIGHLIGHT\n#include \"ClingNotebook.h\"\nclass FCellType {};\nCppImpl::TCppScope_t Scope;")));
	TestFalse(
		TEXT("Stage 1 blocks deep-member compile-complete precise case"),
		ShouldRunPreciseSemanticTokens(EPreciseSemanticPhase::CompileComplete, TEXT("// UECLING_AST_HIGHLIGHT\nUObject* Obj = nullptr;\nauto Class = Obj->GetClass();")));

	FPlatformMisc::SetEnvironmentVar(TEXT("CLING_AST_PRECISE_STAGE"), TEXT("2"));
	TestTrue(
		TEXT("Stage 2 allows include-based code"),
		ShouldRunPreciseSemanticTokens(EPreciseSemanticPhase::CompileComplete, TEXT("// UECLING_AST_HIGHLIGHT\n#include \"ClingNotebook.h\"\nint Value = 42;")));
	TestTrue(
		TEXT("Stage 2 allows deep-member compile-complete precise case for live testing"),
		ShouldRunPreciseSemanticTokens(EPreciseSemanticPhase::CompileComplete, TEXT("// UECLING_AST_HIGHLIGHT\nUObject* Obj = nullptr;\nauto Class = Obj->GetClass();")));

	FPlatformMisc::SetEnvironmentVar(TEXT("CLING_AST_PRECISE_STAGE"), TEXT("3"));
	TestTrue(
		TEXT("Stage 3 allows experimental template-heavy compile-complete case"),
		ShouldRunPreciseSemanticTokens(EPreciseSemanticPhase::CompileComplete, TEXT("// UECLING_AST_HIGHLIGHT\ntemplate<typename T> T Id(T Value) { return Value; }")));

	FPlatformMisc::SetEnvironmentVar(TEXT("CLING_AST_PRECISE_ENABLE"), *PreviousEnable);
	FPlatformMisc::SetEnvironmentVar(TEXT("CLING_AST_PRECISE_STAGE"), *PreviousStage);
	if (Setting)
	{
		Setting->NotebookPreciseSemanticStageOverride = PreviousStageOverride;
	}

	TestFalse(
		TEXT("Compile-complete precise semantic tokens are blocked for empty code"),
		ShouldRunPreciseSemanticTokens(EPreciseSemanticPhase::CompileComplete, TEXT("   \n\t")));

	return true;
}

#endif
