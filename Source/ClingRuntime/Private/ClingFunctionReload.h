#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
class FJsonObject;

namespace ClingFileScripts::Functions
{
// Both immediate adoption and startup validation restrict a code-only
// companion to the exact directory of its verified base.
bool ReadChangesPath(const FJsonObject& Result, const FString& Dll, FString& Out);
struct FTransaction;
struct FPlan
{
	bool bFunctionsOnly = false;
	TSharedPtr<FTransaction> Pending;

	// Read/Bind can fail. Neither may change the live routing table.
	bool Read(const FJsonObject& Result, const FString& Dll, bool bCanUpdate, FString& Error);
	// Every non-null result owns a reference, including a cache hit for
	// the same DLL. The caller releases it unless adoption takes ownership.
	bool Load(void*& Handle) const;
	bool Bind(void* Handle, FString& Error);
	void Commit(bool bCanonical = true);

private:
	FString Image;
};
// Advisory quiescence check for editor-only migrations. The host must also
// stop issuing new work against objects about to be reinstanced.
bool HasReaders();
void Collect();
}
#endif
