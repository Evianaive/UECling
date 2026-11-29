#pragma once

#include "ClingNotebook.h"

namespace ClingNotebookSemanticPolicy
{
	enum class EPreciseSemanticPhase : uint8
	{
		Draft,
		CompileComplete
	};

	struct FDraftSemanticRequest
	{
		int32 Revision = 0;
		int32 ParentEpoch = 0;
		FGuid CellId;
		FString Code;
	};

	bool PrepareDraftSemanticRequest(
		FClingNotebookCellData& CellData,
		int32 CurrentParentEpoch,
		FDraftSemanticRequest& OutRequest);

	bool TryApplyDraftSemanticResult(
		FClingNotebookCellData& CellData,
		int32 CurrentParentEpoch,
		const FGuid& CellId,
		int32 Revision,
		int32 ParentEpoch,
		TArray<FClingSemanticToken>&& Tokens);

	bool HasCurrentDraftSemanticTokens(
		const FClingNotebookCellData& CellData,
		int32 CurrentParentEpoch);

	bool ShouldRunPreciseSemanticTokens(
		EPreciseSemanticPhase Phase,
		const FString& Code);
}
