#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
// Generated boundaries, never guessed from C++ text. The complete source is
// still used for editor diagnostics, stale-result detection and disk receipts.
struct FClingScriptEdit
{
	struct FPart
	{
		FString Symbol;
		int32 Begin, End, ExportBegin, ExportEnd;
		FString BodyKey(const FString& Source) const;
	};
	TArray<FPart> Parts;
	int32 ConstructorBegin = INDEX_NONE, ConstructorEnd = INDEX_NONE;
	TSharedPtr<const struct FClingScriptVersion> Base;
	bool MayNeedCompiler(const FString& Source) const;
	FString Project(const FString& Source, const FString& Keep, bool bDropExports, bool bReuseConstructor = false) const;
};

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
	void Record(const TSharedPtr<FJsonObject>& Fields, const FString& Dll, const FGuid& Session, void* Handle = nullptr);
	void Capture(const FString& Proof, const FString& Session, void* Handle);
	void DescribeEdit(const TSharedRef<class FJsonObject>& Request) const;
	bool Plan(const FString& Source, const TSharedRef<class FJsonObject>& Check);
	void AcceptPlan(const TSharedRef<class FJsonObject>& Request, void*& Existing);
	bool IsFragment() const { return bPartial; }
	bool ReusesConstructor() const;
	void* MethodImage(const TCHAR* Symbol) const;
	bool MatchesConstructor(const TArray<uint32>& ClassLayout, const TArray<uint32>& MethodLayout) const;
	TSharedPtr<const FClingScriptVersion> Version;
	TSharedPtr<const FClingScriptVersion> Expected;
	void Publish(const FString& Asset);
	void Invalidate() const;
	static bool Reserve(const FString& Dll);
	static bool ReserveImages(TConstArrayView<FString> Images);

	FString Owner, Key;
	bool bRestore = false;
	bool bEditProtocol = false;

private:
	bool ReadTicket(const TSharedRef<class FJsonObject>& Request, FString& File, FGuid* ObjectSession) const;
	FString ObjectKey, ObjectReceipt, PendingObject;
	TSharedPtr<const FClingScriptEdit> Edit;
	TSharedPtr<FClingScriptVersion> Draft;
	FString Delta, Changed;
	bool bPartial = false;
	FString Receipt, Pending;
};
#endif
