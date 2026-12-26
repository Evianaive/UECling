#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
class FJsonObject;

namespace ClingFileScripts::Functions
{
struct FTransaction;
struct FPlan
{
	FString Image;
	bool bFunctionsOnly = false;
	TSharedPtr<FTransaction> Pending;

	// Read/Bind can fail. Neither may change the live routing table.
	bool Read(const FJsonObject& Result, const FString& Dll, bool bCanUpdate, FString& Error);
	bool Bind(void* Handle, FString& Error);
	void Commit(bool bCanonical = true);
};
// Advisory quiescence check for editor-only migrations. The host must also
// stop issuing new work against objects about to be reinstanced.
bool HasReaders();
void Collect();
}
#endif
