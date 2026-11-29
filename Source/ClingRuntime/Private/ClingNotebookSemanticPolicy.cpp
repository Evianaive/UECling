#include "ClingNotebookSemanticPolicy.h"
#include "ClingSetting.h"
#include "HAL/PlatformMisc.h"

namespace ClingNotebookSemanticPolicy
{
	namespace
	{
		static const TCHAR* kAstOptInMarker = TEXT("UECLING_AST_HIGHLIGHT");
		static const TCHAR* kAstPreciseStageEnv = TEXT("CLING_AST_PRECISE_STAGE");
		constexpr int32 kCompileCompleteMaxCodeLen = 4096;
		constexpr int32 kCompileCompleteMaxLineCount = 120;
		const TArray<const TCHAR*> kStage1RiskyPatterns = {
			TEXT("template"),
			TEXT("concept "),
			TEXT("requires "),
			TEXT("module "),
			TEXT("export module"),
			TEXT("->"),
			TEXT("co_await"),
			TEXT("co_return")
		};

		const TArray<const TCHAR*> kStage2RiskyPatterns = {
			TEXT("template"),
			TEXT("concept "),
			TEXT("requires "),
			TEXT("module "),
			TEXT("export module"),
			TEXT("co_await"),
			TEXT("co_return")
		};

		bool IsAstPreciseEnvEnabled()
		{
			const FString EnvValue = FPlatformMisc::GetEnvironmentVariable(TEXT("CLING_AST_PRECISE_ENABLE"));
			return EnvValue.Equals(TEXT("1"), ESearchCase::CaseSensitive)
				|| EnvValue.Equals(TEXT("true"), ESearchCase::IgnoreCase)
				|| EnvValue.Equals(TEXT("on"), ESearchCase::IgnoreCase);
		}

		int32 CountLines(const FString& Code)
		{
			if (Code.IsEmpty())
			{
				return 0;
			}

			int32 LineCount = 1;
			for (TCHAR Ch : Code)
			{
				if (Ch == TEXT('\n'))
				{
					++LineCount;
				}
			}
			return LineCount;
		}

		int32 GetAstPreciseStage()
		{
			if (const UClingSetting* Setting = GetDefault<UClingSetting>())
			{
				const int32 OverrideStage = Setting->NotebookPreciseSemanticStageOverride;
				if (OverrideStage >= 0)
				{
					return FMath::Clamp(OverrideStage, 0, 3);
				}
			}

			const FString EnvValue = FPlatformMisc::GetEnvironmentVariable(kAstPreciseStageEnv);
			if (EnvValue.IsEmpty())
			{
				return 0;
			}

			return FMath::Max(0, FCString::Atoi(*EnvValue));
		}

		bool HasRiskyPattern(const FString& Code, const TArray<const TCHAR*>& Patterns)
		{
			for (const TCHAR* Pattern : Patterns)
			{
				if (Code.Contains(Pattern, ESearchCase::IgnoreCase))
				{
					return true;
				}
			}
			return false;
		}
	}

	bool PrepareDraftSemanticRequest(
		FClingNotebookCellData& CellData,
		int32 CurrentParentEpoch,
		FDraftSemanticRequest& OutRequest)
	{
		++CellData.DraftSemanticRevision;
		CellData.AppliedDraftSemanticRevision = INDEX_NONE;
		CellData.bDraftSemanticRequestPending = true;
		CellData.DraftSemanticParentEpoch = CurrentParentEpoch;
		CellData.DraftSemanticTokens.Reset();

		if (!CellData.RuntimeCellId.IsValid())
		{
			CellData.RuntimeCellId = FGuid::NewGuid();
		}

		OutRequest.Revision = CellData.DraftSemanticRevision;
		OutRequest.ParentEpoch = CurrentParentEpoch;
		OutRequest.CellId = CellData.RuntimeCellId;
		OutRequest.Code = CellData.Content;

		if (OutRequest.Code.TrimStartAndEnd().IsEmpty())
		{
			CellData.bDraftSemanticRequestPending = false;
			return false;
		}

		return true;
	}

	bool TryApplyDraftSemanticResult(
		FClingNotebookCellData& CellData,
		int32 CurrentParentEpoch,
		const FGuid& CellId,
		int32 Revision,
		int32 ParentEpoch,
		TArray<FClingSemanticToken>&& Tokens)
	{
		if (CellData.RuntimeCellId != CellId
			|| Revision != CellData.DraftSemanticRevision
			|| ParentEpoch != CurrentParentEpoch)
		{
			return false;
		}

		CellData.AppliedDraftSemanticRevision = Revision;
		CellData.bDraftSemanticRequestPending = false;
		CellData.DraftSemanticParentEpoch = ParentEpoch;
		CellData.DraftSemanticTokens = MoveTemp(Tokens);
		return true;
	}

	bool HasCurrentDraftSemanticTokens(
		const FClingNotebookCellData& CellData,
		int32 CurrentParentEpoch)
	{
		return CellData.AppliedDraftSemanticRevision == CellData.DraftSemanticRevision
			&& CellData.DraftSemanticParentEpoch == CurrentParentEpoch
			&& !CellData.DraftSemanticTokens.IsEmpty();
	}

	bool ShouldRunPreciseSemanticTokens(
		EPreciseSemanticPhase Phase,
		const FString& Code)
	{
		if (Phase == EPreciseSemanticPhase::Draft)
		{
			UE_LOG(LogTemp, Log, TEXT("ClingHighlight[PrecisePolicy] Phase=Draft Allow=0 Reason=DraftDisabled"));
			return false;
		}

		const FString TrimmedCode = Code.TrimStartAndEnd();
		if (TrimmedCode.IsEmpty())
		{
			UE_LOG(LogTemp, Log, TEXT("ClingHighlight[PrecisePolicy] Phase=CompileComplete Allow=0 Reason=EmptyCode"));
			return false;
		}

		const int32 LineCount = CountLines(Code);
		if (Code.Len() > kCompileCompleteMaxCodeLen)
		{
			UE_LOG(LogTemp, Warning, TEXT("ClingHighlight[PrecisePolicy] Phase=CompileComplete Allow=0 Reason=CodeTooLong Len=%d MaxLen=%d Lines=%d"),
				Code.Len(),
				kCompileCompleteMaxCodeLen,
				LineCount);
			return false;
		}

		if (LineCount > kCompileCompleteMaxLineCount)
		{
			UE_LOG(LogTemp, Warning, TEXT("ClingHighlight[PrecisePolicy] Phase=CompileComplete Allow=0 Reason=TooManyLines Lines=%d MaxLines=%d Len=%d"),
				LineCount,
				kCompileCompleteMaxLineCount,
				Code.Len());
			return false;
		}

		const bool bOptInByMarker = Code.Contains(kAstOptInMarker);
		const bool bOptInByEnv = IsAstPreciseEnvEnabled();
		if (!bOptInByMarker && !bOptInByEnv)
		{
			UE_LOG(LogTemp, Log, TEXT("ClingHighlight[PrecisePolicy] Phase=CompileComplete Allow=0 Reason=OptInRequired Len=%d Lines=%d Marker=0 Env=0"),
				Code.Len(),
				LineCount,
				0,
				0);
			return false;
		}

		const int32 Stage = GetAstPreciseStage();
		if (Stage <= 0)
		{
			UE_LOG(LogTemp, Warning, TEXT("ClingHighlight[PrecisePolicy] Phase=CompileComplete Allow=0 Reason=StageDisabled Len=%d Lines=%d Stage=%d Marker=%d Env=%d"),
				Code.Len(),
				LineCount,
				Stage,
				bOptInByMarker ? 1 : 0,
				bOptInByEnv ? 1 : 0);
			return false;
		}

		if (Stage == 1 && HasRiskyPattern(Code, kStage1RiskyPatterns))
		{
			UE_LOG(LogTemp, Warning, TEXT("ClingHighlight[PrecisePolicy] Phase=CompileComplete Allow=0 Reason=Stage1RiskyPattern Len=%d Lines=%d Stage=%d Marker=%d Env=%d"),
				Code.Len(),
				LineCount,
				Stage,
				bOptInByMarker ? 1 : 0,
				bOptInByEnv ? 1 : 0);
			return false;
		}

		if (Stage == 2 && HasRiskyPattern(Code, kStage2RiskyPatterns))
		{
			UE_LOG(LogTemp, Warning, TEXT("ClingHighlight[PrecisePolicy] Phase=CompileComplete Allow=0 Reason=Stage2RiskyPattern Len=%d Lines=%d Stage=%d Marker=%d Env=%d"),
				Code.Len(),
				LineCount,
				Stage,
				bOptInByMarker ? 1 : 0,
				bOptInByEnv ? 1 : 0);
			return false;
		}

		if (Stage >= 3)
		{
			UE_LOG(LogTemp, Log, TEXT("ClingHighlight[PrecisePolicy] Phase=CompileComplete Allow=1 Reason=StageExperimental Len=%d Lines=%d Stage=%d Marker=%d Env=%d"),
				Code.Len(),
				LineCount,
				Stage,
				bOptInByMarker ? 1 : 0,
				bOptInByEnv ? 1 : 0);
			return true;
		}

		UE_LOG(LogTemp, Log, TEXT("ClingHighlight[PrecisePolicy] Phase=CompileComplete Allow=1 Reason=StageAllowed Len=%d Lines=%d Stage=%d Marker=%d Env=%d"),
			Code.Len(),
			LineCount,
			Stage,
			bOptInByMarker ? 1 : 0,
			bOptInByEnv ? 1 : 0);
		return true;
	}
}
