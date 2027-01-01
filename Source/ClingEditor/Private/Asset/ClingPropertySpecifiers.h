#pragma once

#include "CoreMinimal.h"

struct FBPVariableDescription;
struct FClingMethodDeclarationReader;

/** The UPROPERTY declaration, independent of the C++ storage type and initializer. */
struct FClingPropertySpecifiers
{
	uint64 Flags = 0;
	TMap<FName, FString> Metadata;
	// Source spelling stays in Metadata. Only the Blueprint variable needs UE class paths.
	TMap<FName, FString> ResolvedClassFilters;
	static constexpr uint64 DelegateFlags = CPF_BlueprintAssignable | CPF_BlueprintCallable | CPF_BlueprintAuthorityOnly;

	// The editor and parser must agree about mutually exclusive spellings.
	enum class EGroup { None, Edit, Blueprint, Display };
	struct FOption
	{
		const TCHAR* Name;
		uint64 Flags;
		EGroup Group = EGroup::None;
	};
	static TConstArrayView<FOption> SupportedOptions();

	enum class EOwner { ScriptBlueprint, ScriptStruct };
	// Optional source spans for visual edits. Keep commas in quoted values,
	// nested metadata and unrelated specifiers out of the edited range.
	struct FOptionSpan
	{
		FName Key;
		int32 Begin, End;
		bool bNested;
	};
	bool Read(FClingMethodDeclarationReader& Reader, EOwner Owner, TArray<FOptionSpan>* Spans = nullptr);
	static bool ReadInitializer(FClingMethodDeclarationReader& Reader, bool& bPresent, int32& Begin, int32& End);

	// Only change flags we implement and metadata owned by the source. K2 owns
	// the identity, pin type, object-specific flags and other editor metadata.
	bool MayRemoveMetadata(const FBPVariableDescription& Variable, const FString& AcceptedText) const;
	bool ApplyTo(FBPVariableDescription& Variable, const FClingPropertySpecifiers* Previous) const;
};
