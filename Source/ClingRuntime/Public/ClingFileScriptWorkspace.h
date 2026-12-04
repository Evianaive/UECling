#pragma once

#include "Containers/UnrealString.h"
#include "Delegates/Delegate.h"

namespace ClingFileScripts
{
struct FStatus
{
	FString Phase;
	FString Message;
	FString ActiveGeneration;
	FString CandidateGeneration;
	FString LogPath;
	FString DiagnosticFile;
	int32 DiagnosticLine = 0;
	FString ClassPath;
	FString SourceFile;
	int32 SourceLine = 0;
	FString Affected;
};

CLINGRUNTIME_API bool PrepareWorkspace(FString& OutPath, FString& OutError);
CLINGRUNTIME_API FStatus GetStatus();
CLINGRUNTIME_API FSimpleMulticastDelegate& OnActiveClassChanged();
CLINGRUNTIME_API void RequestBuild();
}
