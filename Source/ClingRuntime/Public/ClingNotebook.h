#pragma once

#include "CoreMinimal.h"
#include "UObject/NoExportTypes.h"
#include "Async/Future.h"
#include "Tasks/Task.h"
#include "ClingCoroUtils.h"
#include "ClingSemanticInfoProvider.h"
#include "CppInterOp/CppInterOp.h"
#include "ClingPropertyBag/ClingPropertyBag.h"
#include "ClingNotebook.generated.h"

UENUM(BlueprintType)
enum class EClingCellCompilationState : uint8
{
	Idle,
	Compiling,
	Completed
};

USTRUCT(BlueprintType)
struct FClingCellCompilationResult
{
	GENERATED_BODY()

	UPROPERTY(VisibleAnywhere, Category = "Cling")
	FString ErrorOutput;

	UPROPERTY(VisibleAnywhere, Category = "Cling")
	bool bSuccess = false;
};


#if WITH_EDITORONLY_DATA
UENUM()
enum class EClingNotebookSymbolKind : uint8
{
	Function,
	Variable
};

USTRUCT()
struct FClingNotebookTypeDesc
{
	GENERATED_BODY()

	UPROPERTY(VisibleAnywhere, Category="Cling")
	FString OriginalType;

	UPROPERTY(VisibleAnywhere, Category="Cling")
	EClingPropertyBagPropertyType ValueType = EClingPropertyBagPropertyType::None;

	UPROPERTY(VisibleAnywhere, Category="Cling")
	TArray<EClingPropertyBagContainerType> ContainerTypes;

	UPROPERTY(VisibleAnywhere, Category="Cling")
	TObjectPtr<UObject> ValueTypeObject = nullptr;

	UPROPERTY(VisibleAnywhere, Category="Cling")
	EClingPropertyBagPropertyType KeyType = EClingPropertyBagPropertyType::None;

	UPROPERTY(VisibleAnywhere, Category="Cling")
	TObjectPtr<UObject> KeyTypeObject = nullptr;

	UPROPERTY(VisibleAnywhere, Category="Cling")
	bool bSupported = false;

	UPROPERTY(VisibleAnywhere, Category="Cling")
	bool bIsVoid = false;
};

USTRUCT()
struct FClingNotebookParamDesc
{
	GENERATED_BODY()

	UPROPERTY(VisibleAnywhere, Category="Cling")
	FName Name;

	UPROPERTY(VisibleAnywhere, Category="Cling")
	FClingNotebookTypeDesc Type;
};

USTRUCT()
struct FClingNotebookSymbolDesc
{
	GENERATED_BODY()

	UPROPERTY(VisibleAnywhere, Category="Cling")
	EClingNotebookSymbolKind Kind = EClingNotebookSymbolKind::Function;

	UPROPERTY(VisibleAnywhere, Category="Cling")
	FName Name;

	UPROPERTY(VisibleAnywhere, Category="Cling")
	FClingNotebookTypeDesc ReturnType;

	UPROPERTY(VisibleAnywhere, Category="Cling")
	TArray<FClingNotebookParamDesc> Params;

	UPROPERTY(VisibleAnywhere, Category="Cling")
	FClingNotebookTypeDesc ValueType;
};

USTRUCT(BlueprintType)
struct FClingFunctionSignature
{
	GENERATED_BODY()

	UPROPERTY(VisibleAnywhere, Category = "Cling")
	FName Name;

	UPROPERTY(VisibleAnywhere, Category = "Cling")
	FClingNotebookTypeDesc ReturnType;

	UPROPERTY(EditAnywhere, Category = "Cling", meta = (FixedLayout))
	FClingInstancedPropertyBag Parameters;

	UPROPERTY(VisibleAnywhere, Category = "Cling")
	int32 OriginalNumArgs = 0;

	FClingFunctionSignature() = default;

	TDelegate<void(const struct FClingFunctionSignature&)> OnExecute;

	CppImpl::JitCall CachedCall;
};

USTRUCT()
struct FClingFunctionSignatures
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, Category = "Cling")
	TArray<FClingFunctionSignature> Signatures;
};
#endif

/**
 * Notebook cell data for persistent storage
 */
USTRUCT(BlueprintType)
struct FClingNotebookCellData
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, Category = "Cling")
	FString Content;

	UPROPERTY(EditAnywhere, Category = "Cling")
	FString Output;

	UPROPERTY(EditAnywhere, Category = "Cling")
	bool bHasOutput = false;

	UPROPERTY(EditAnywhere, Category = "Cling")
	bool bIsExpanded = true;

	UPROPERTY(EditAnywhere, Category = "Cling")
	bool bExecuteInGameThread = false;

	UPROPERTY(Transient)
	EClingCellCompilationState CompilationState = EClingCellCompilationState::Idle;

	UPROPERTY(Transient)
	FClingCellCompilationResult LastCompilationResult;

	UPROPERTY(Transient)
	int32 DraftSemanticRevision = 0;

	UPROPERTY(Transient)
	int32 AppliedDraftSemanticRevision = INDEX_NONE;

	UPROPERTY(Transient)
	bool bDraftSemanticRequestPending = false;

	UPROPERTY(Transient)
	int32 DraftSemanticParentEpoch = 0;

	UPROPERTY(Transient)
	TArray<FClingSemanticToken> DraftSemanticTokens;

	UPROPERTY(Transient)
	FGuid RuntimeCellId;

#if WITH_EDITORONLY_DATA
	UPROPERTY(EditAnywhere, Category = "Cling")
	FClingFunctionSignatures SavedSignatures;
#endif
};

struct FClingInterpreterResult
{
	CppImpl::CppInterpWrapper Interpreter;
	bool bSuccess = false;
	FString ErrorMessage;

	FClingInterpreterResult() = default;
	explicit FClingInterpreterResult(const CppImpl::CppInterpWrapper& InInterpreter)
		: Interpreter(InInterpreter), bSuccess(Interpreter.GetInterpreter() != nullptr) {}
	FClingInterpreterResult(const CppImpl::CppInterpWrapper& InInterpreter, const FString& InError)
		: Interpreter(InInterpreter), bSuccess(Interpreter.GetInterpreter() != nullptr), ErrorMessage(InError) {}
};

/**
 * Cling Notebook Asset
 */
UCLASS(BlueprintType)
class CLINGRUNTIME_API UClingNotebook : public UObject
{
	GENERATED_BODY()

public:
	virtual void FinishDestroy() override;

	UPROPERTY(EditAnywhere, Category = "Cling")
	TArray<FClingNotebookCellData> Cells;

	UPROPERTY(EditAnywhere, Category = "Cling")
	bool bShowCodeInline = false;

	FClingSemanticInfoProvider SemanticInfoProvider;
	const FClingSemanticInfoProvider& GetUsableSemanticInfoProvider() const;

	UPROPERTY(Transient)
	int32 SelectedCellIndex = -1;

	/** PCH Profile to use for this notebook's interpreter */
	UPROPERTY(EditAnywhere, Category = "Cling")
	FName PCHProfile{ TEXT("Default") };

	DECLARE_MULTICAST_DELEGATE_OneParam(FOnCellSelectionChanged, int32);
	FOnCellSelectionChanged OnCellSelectionChanged;
	DECLARE_MULTICAST_DELEGATE_OneParam(FOnDraftSemanticHighlightChanged, int32);
	FOnDraftSemanticHighlightChanged OnDraftSemanticHighlightChanged;

	void SetSelectedCell(int32 Index);

	// Compilation state
	bool bIsCompiling = false;
	bool bIsInitializingInterpreter = false;  // Exposed for UI
	TSet<int32> CompilingCells;
	TArray<int32> ExecutionQueue;
	bool bIsProcessingQueue = false;

	// Interpreter management
	CppImpl::CppInterpWrapper& GetInterpreter();
	ClingCoro::TClingTask<FClingInterpreterResult> GetInterpreterAsync();
	void RestartInterpreter();

private:
	// Async operations using Coroutines
	ClingCoro::TClingTask<FClingInterpreterResult> StartInterpreterAsync();
	ClingCoro::TClingTask<FClingCellCompilationResult> CompileCellAsync(CppImpl::CppInterpWrapper& Interp, int32 CellIndex);
	void OnCellCompilationComplete(int32 CellIndex, const FClingCellCompilationResult& Result);

	// Static coroutine: avoids MSVC lambda-coroutine capture-dangling-pointer bug.
	// Parameters are copied into the coroutine frame (unlike lambda captures which
	// store a pointer to the stack-allocated closure object).
	static ClingCoro::TClingTask<void> ProcessCellCoro(TWeakObjectPtr<UClingNotebook> WeakThis, int32 CellIndex);
	static ClingCoro::TClingTask<void> RequestDraftSemanticHighlightCoro(
		TWeakObjectPtr<UClingNotebook> WeakThis,
		int32 CellIndex,
		FGuid CellId,
		int32 Revision,
		int32 ParentEpoch,
		FString Code,
		FString VirtualFileName);
	FGuid GetOrAssignRuntimeCellId(int32 CellIndex);

#if WITH_EDITOR
	void UpdateCellSignatures(int32 CellIndex);
#endif

	// Compilation execution (extracted common logic)
	FClingCellCompilationResult ExecuteCellCompilation(CppImpl::CppInterpWrapper& Interp, const FString& Code);


public:
	// Cell Management
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Cling|Testing")
	void RunCellForTesting(int32 InIndex);

	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Cling|Testing")
	void RunToHereForTesting(int32 InIndex);

	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Cling|Testing")
	void RequestDraftSemanticHighlightForTesting(int32 CellIndex);

	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Cling|Testing")
	void RestartInterpreterForTesting();

	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Cling|Testing")
	void SetCellContentForTesting(int32 CellIndex, const FString& NewContent);

	UFUNCTION(BlueprintPure, Category = "Cling|Testing")
	int32 GetDraftSemanticTokenCountForTesting(int32 CellIndex) const;

	UFUNCTION(BlueprintPure, Category = "Cling|Testing")
	int32 GetCompiledSemanticTokenCountForTesting() const;

	UFUNCTION(BlueprintPure, Category = "Cling|Testing")
	bool HasPendingDraftSemanticRequestForTesting(int32 CellIndex) const;

	UFUNCTION(BlueprintPure, Category = "Cling|Testing")
	FString GetCellCompilationStateNameForTesting(int32 CellIndex) const;

	void AddNewCell(int32 InIndex = -1);
	void DeleteCell(int32 InIndex);

	// Execution Logic
	void RunCell(int32 InIndex);
	void RunToHere(int32 InIndex);
	void UndoToHere(int32 InIndex);
	void ProcessNextInQueue();
	
#if WITH_EDITOR
	void ExecuteFunction(const FClingFunctionSignature& Signature);
#endif
	void RequestDraftSemanticHighlight(int32 CellIndex);
	void ApplyDraftSemanticHighlightResult(int32 CellIndex, FGuid CellId, int32 Revision, int32 ParentEpoch, TArray<FClingSemanticToken> Tokens);
	void InvalidateDraftSemanticState(int32 CellIndex);
	void InvalidateAllDraftSemanticState();
	const TArray<FClingSemanticToken>* GetCurrentDraftSemanticTokens(int32 CellIndex) const;
	bool HasCurrentDraftSemanticTokens(int32 CellIndex) const;
	bool ShouldAllowPreciseSemanticTokens(int32 CellIndex) const;

	// State Queries
	FClingNotebookCellData* GetSelectedCellData();
	bool IsCellReadOnly(int32 Index) const;
	bool IsCellDeletable(int32 Index) const;
	bool IsCellAddableBelow(int32 Index) const;

#if WITH_EDITOR
	void OpenInIDE();
	void BackFromIDE();
	bool TryGetSectionContentFromFile(int32 SectionIndex, FString& OutContent) const;
	bool TryGetSectionSymbolsFromFile(int32 SectionIndex, TArray<FClingNotebookSymbolDesc>& OutSymbols) const;
#endif

private:
	CppImpl::CppInterpWrapper Interpreter;
	int32 DraftSemanticParentEpoch = 0;
};
