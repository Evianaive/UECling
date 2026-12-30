#pragma once

#include "CoreMinimal.h"
#include "ClingInterpreterSession.generated.h"

struct FClingFunctionSignature;
struct FClingSemanticInfoProvider;
class FClingRuntimeModule;
class UClingNotebook;

UENUM(BlueprintType)
enum class EClingInterpreterBackend : uint8
{
	Embedded,
	ExternalWorker
};

struct FClingInterpreterExecutionResult
{
	bool bSuccess = false;
	FString Output;
	FString Diagnostics;
};

class FClingInterpreterScope
{
public:
	bool IsValid() const { return Token > 0; }

private:
	friend class FClingInterpreterSession;
	FGuid Owner;
	int32 Token = 0;
};

/** Copyable handle to one live interpreter session. Each operation completes before returning. */
class CLINGRUNTIME_API FClingInterpreterSession
{
public:
	static FClingInterpreterSession Create(EClingInterpreterBackend Backend, FName Profile, FString& OutError,
		bool bRefillOnHit = true, const TCHAR* Consumer = TEXT("Notebook"), class FClingCompileTrace* Trace = nullptr,
		const struct FClingMethodSource* Script = nullptr);

	bool IsValid() const { return State.IsValid(); }
	FGuid GetId() const;
	FString GetCompilerLabel() const;
	FString GetCompilerDetail() const;
	static FString PreviewMethodCompiler();
	FClingInterpreterExecutionResult Process(const FString& Code) const;
	bool EvaluateInteger(const FString& Expression, int64& OutValue, FString& OutError) const;
	FClingInterpreterScope GetScope(const FString& Name, FString& OutError) const;
	FString GetName(const FClingInterpreterScope& Scope, FString& OutError) const;

private:
	friend class UClingNotebook;
	friend class UClingScriptBlueprint;
	friend class FClingMethodBuild;
	friend class FClingRuntimeModule;
	friend struct FClingConsoleQueue;
	static FClingInterpreterSession CreateImpl(EClingInterpreterBackend Backend, FName Profile, FString& OutError,
		bool bRefillOnHit, const TCHAR* Consumer, FClingCompileTrace* Trace, const FClingMethodSource* Script,
		bool bTextImports);
#if WITH_EDITOR
	TSharedPtr<struct FClingScriptArtifact> GetScriptArtifact() const;
	static bool CompileGroup(TConstArrayView<FClingMethodSource> Sources, FClingCompileTrace& Trace,
		TArray<FClingInterpreterSession>& Sessions, TArray<FString>& Messages, FString& Error);
	bool CompileMethod(const FClingMethodSource& Source, FClingCompileTrace& Trace, FString& Error, FString& Messages,
		struct FClingConsoleCall* Call = nullptr);
#endif
	FClingInterpreterExecutionResult ProcessTraced(const FString& Code, class FClingCompileTrace& Trace,
		struct FClingConsoleCall* Call = nullptr) const;
	FClingInterpreterExecutionResult CheckSource(const FString& Code) const;
	void* GetArtifactExport(const TCHAR* Name) const;
	void Refill() const;
	void RefreshSemanticInfo(FClingSemanticInfoProvider& Provider) const;
#if WITH_EDITOR
	bool ExtractFunctionSignatures(const FString& Code, TArray<FClingFunctionSignature>& Signatures) const;
	void ExecuteEditorFunction(const FClingFunctionSignature& Signature) const;
#endif

	struct FState;
	struct FEmbedded;
	struct FExternal;
	TSharedPtr<FState, ESPMode::ThreadSafe> State;
};
