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
	bool ReadObject(const TSharedRef<class FJsonObject>& Request, FString& Object, FGuid& Session) const;
	const FString& InputKey() const { return ObjectKey.IsEmpty() ? Key : ObjectKey; }
	void JoinGroup(const FString& Group);
	void Record(const TSharedPtr<FJsonObject>& Fields, const FString& Dll, const FGuid& Session);
	void Publish(const FString& Asset);
	void Invalidate() const;
	static bool Reserve(const FString& Dll);

	FString Owner, Key;
	bool bRestore = false;

private:
	bool ReadTicket(const TSharedRef<class FJsonObject>& Request, FString& File, FGuid* ObjectSession) const;
	FString ObjectKey, ObjectReceipt, PendingObject;
	FString Receipt, Pending;
};
#endif
