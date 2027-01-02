#pragma once

#include "CoreMinimal.h"

FString FindClingCompilerWorker();

#if WITH_EDITOR && PLATFORM_WINDOWS
class FJsonObject;

struct FClingWorkerReply
{
	TSharedPtr<FJsonObject> Fields;
	FString Error;
	bool bSuccess = false;
	TArray<uint8> Object;
	bool bExited = false;
};

class FClingInterpreterWorker
{
public:
	FClingInterpreterWorker();
	~FClingInterpreterWorker();

	bool Open(FName Profile, const FString& PCH, const TArray<FString>& Arguments, const FString& OutputDirectory,
		FString& OutError, const TArray<FString>& Imports, const FString& EnvironmentId, bool bMemoryLink, const TCHAR* Consumer,
		const FString& ScriptOwner = FString());
	FClingWorkerReply Send(const TCHAR* Operation, const TSharedRef<FJsonObject>& Request);
	FClingWorkerReply Link(const TSharedRef<FJsonObject>& Request, FJsonObject& Timing);
	const FString& GetAllocationLibrary() const { return AllocationLibrary; }
	bool SupportsScriptEdits() const { return bScriptEdits; }
	static void InvalidateTemplates(FName Profile = NAME_None);
	static const TCHAR* MissingEditorModule(const TArray<FString>& Arguments, FString* OutDetail = nullptr);
	static TConstArrayView<const TCHAR*> GetEditorImports();
	// Use the same imports for validating adopted PCMs and attaching code.
	static TArray<FString> ResolveLinkLibraries(TArray<FString> Libraries);

private:
	FString AllocationLibrary;
	bool bScriptEdits = false;
	struct FProcess;
	TUniquePtr<FProcess> Process;
	FCriticalSection Mutex;
};
#endif
