#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Delegates/Delegate.h"
#include "Templates/Function.h"

class UClass;

namespace ClingFileScripts
{
CLINGRUNTIME_API FString GetProfilePath();
struct FSourceClass
{
	FString ClassPath;
	FString SourceFile;
	int32 SourceLine = 0;
	bool operator==(const FSourceClass&) const = default;
};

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
DECLARE_MULTICAST_DELEGATE_OneParam(FSourceChanged, const FString&);
CLINGRUNTIME_API FSourceChanged& OnSourceChanged();
CLINGRUNTIME_API FSimpleMulticastDelegate& OnBuildStatusChanged();
CLINGRUNTIME_API FSimpleMulticastDelegate& OnActiveClassChanged();
DECLARE_DELEGATE_RetVal(bool, FCanReinstanceTypedScript);
DECLARE_DELEGATE_RetVal_TwoParams(bool, FReinstanceTypedScript, UClass*, TFunctionRef<UClass*()>);
CLINGRUNTIME_API FCanReinstanceTypedScript& CanReinstanceTypedScript();
CLINGRUNTIME_API FReinstanceTypedScript& OnReinstanceTypedScript();
CLINGRUNTIME_API void RequestBuild();
/** Re-publish the current code after attaching VS. All input and ABI checks still apply. */
CLINGRUNTIME_API void RequestDebugReload();
}
