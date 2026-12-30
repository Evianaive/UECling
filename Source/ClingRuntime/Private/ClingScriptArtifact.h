#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
// Only an already accepted SBP may read the receipt. A newly linked DLL
// remains private to its candidate until the generated class accepts it.
struct FClingScriptArtifact
{
	static TSharedPtr<FClingScriptArtifact> Create(const struct FClingMethodSource& Source,
		const FString& Environment, const TArray<FString>& Arguments, const FString& AllocationLibrary);

	bool Read(const TSharedRef<class FJsonObject>& Request, FString& Dll) const;
	void JoinGroup(const FString& Group);
	void Record(const TSharedPtr<FJsonObject>& Fields, const FString& Dll, const FGuid& Session);
	void Publish(const FString& Asset);
	void Invalidate() const;
	static bool Reserve(const FString& Dll);

	FString Owner, Key;
	bool bRestore = false;

private:
	bool bGroup = false;
	FString Receipt, Pending;
};
#endif
