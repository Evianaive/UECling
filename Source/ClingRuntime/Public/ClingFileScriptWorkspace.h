#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/UnrealString.h"
#include "Delegates/Delegate.h"
#include "Templates/Function.h"

class UClass;
class UScriptStruct;

namespace ClingFileScripts
{
/** Normalized project-relative source root, fixed for the lifetime of this Editor. */
CLINGRUNTIME_API const FString& SourceDirectory();
CLINGRUNTIME_API FString GetProfilePath();
/** Read a managed entry header with its own generated include. */
CLINGRUNTIME_API bool ReadScriptHeader(const FString& File, FString& Text);
struct FSourceClass
{
	FString ClassPath;
	FString SourceFile;
	int32 SourceLine = 0;
	bool operator==(const FSourceClass&) const = default;
};

/** Last successfully registered definitions. A session package does not
 * redirect assets, register subsystems or migrate existing instances. */
struct FReflection
{
	FString Generation;
	FString SessionPackage;
	TArray<FSourceClass> Classes;
	TArray<FSourceClass> Structs;
};

/** Game thread only. Pass the declared /Script/<module>.<type> path. */
CLINGRUNTIME_API const FReflection& GetLatestReflection();
CLINGRUNTIME_API UClass* FindLatestClass(const FString& DeclaredPath);
CLINGRUNTIME_API UScriptStruct* FindLatestStruct(const FString& DeclaredPath);
CLINGRUNTIME_API FSimpleMulticastDelegate& OnReflectionChanged();

struct FDiagnostic
{
	FString File;
	FString Severity;
	FString Message;
	int32 Line = 0;
	int32 Column = 0;
	bool IsError() const { return Severity == TEXT("error") || Severity == TEXT("fatal error"); }
};

struct FStatus
{
	FString BuildStage;
	FString DebugInfo;
	FString JobId;
	double ElapsedMs = 0;
	uint32 ServicePid = 0;
	FString Phase;
	FString Message;
	FString ActiveGeneration;
	FString CandidateGeneration;
	FString LogPath;
	FString DiagnosticFile;
	int32 DiagnosticLine = 0;
	int32 DiagnosticColumn = 0;
	TArray<FDiagnostic> Diagnostics;
	FString ClassPath;
	FString SourceFile;
	int32 SourceLine = 0;
	TArray<FSourceClass> Classes;
	FString Affected;
	int32 NewPcms = 0;
	int32 CachedPcms = 0;
	bool bUpToDate = false;
};

CLINGRUNTIME_API bool PrepareWorkspace(FString& OutPath, FString& OutError);
CLINGRUNTIME_API FStatus GetStatus();
/** Game thread. Only for uncooked imports and the editor's pre-map check. */
CLINGRUNTIME_API FName GetStartupPackage();
CLINGRUNTIME_API bool HasCanonicalTypes();
CLINGRUNTIME_API bool EnsureStartupTypes();
DECLARE_MULTICAST_DELEGATE_OneParam(FSourceChanged, const FString&);
CLINGRUNTIME_API FSourceChanged& OnSourceChanged();
CLINGRUNTIME_API FSimpleMulticastDelegate& OnBuildStatusChanged();
CLINGRUNTIME_API FSimpleMulticastDelegate& OnActiveClassChanged();
DECLARE_DELEGATE_RetVal(bool, FCanReinstanceTypedScript);
// Once UE has replaced the native class, a dependent Blueprint error
// must not turn the retired class back into the runtime's active class.
enum class EReinstanceResult : uint8 { Failed, Installed, BlueprintErrors };
DECLARE_DELEGATE_RetVal_TwoParams(EReinstanceResult, FReinstanceTypedScript, UClass*, TFunctionRef<UClass*()>);
CLINGRUNTIME_API FCanReinstanceTypedScript& CanReinstanceTypedScript();
DECLARE_DELEGATE_RetVal_FourParams(bool, FCheckScriptPropertyUsers, UClass*, const TArray<FName>&, const TArray<FName>&, FString&);
CLINGRUNTIME_API FCheckScriptPropertyUsers& OnCheckScriptPropertyUsers();
CLINGRUNTIME_API FReinstanceTypedScript& OnReinstanceTypedScript();
DECLARE_DELEGATE_RetVal_TwoParams(bool, FExtendScriptSchema, UScriptStruct*, TFunctionRef<UScriptStruct*()>);
CLINGRUNTIME_API FExtendScriptSchema& OnExtendScriptSchema();
CLINGRUNTIME_API void RequestBuild();
/** Published editor files, keyed by absolute filename. Coalesce only matching watcher echoes. */
CLINGRUNTIME_API void RequestSavedBuild(TMap<FString, TArray<uint8>> Published);
/** Re-publish the current code after attaching VS. All input and ABI checks still apply. */
CLINGRUNTIME_API void RequestDebugReload();
}
