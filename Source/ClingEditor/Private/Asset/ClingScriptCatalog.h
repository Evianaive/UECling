#pragma once

#include "Asset/ClingScriptIncludes.h"
#include "ClingMethodSignature.h"

class UClingScriptBlueprint;
struct FClingScriptDocument;

/** A completion is an editor suggestion. The document parser and Worker remain authoritative. */
struct FClingScriptSymbol
{
	enum class EKind { Type, Function, Method, Field };
	FString Owner;
	FString Name;
	FString Declaration;
	FString Header;
	EKind Kind = EKind::Type;
	bool bStatic = false;
	bool bArguments = false;
	TArray<FString> Dependencies;

	bool IsCall() const { return Kind == EKind::Function || Kind == EKind::Method; }
	FString KindLabel() const;
};

struct FClingScriptSuggestion
{
	FClingScriptSymbol Symbol;
	FString Insert;
	FString Replace;
	FString Hint;
	bool bInsideCall = false;
};

class FClingScriptCatalog
{
public:
	static FString Describe(const FClingMethodInterface& API);
	static void Invalidate();
	void InvalidateAssets() { Revision = 0; }
	void Refresh(const UClingScriptBlueprint& Asset, bool bForce = false);
	void ReadLegacyAssets(const UClingScriptBlueprint& Asset);
	int32 LegacyCount() const { return LegacyAssets.Num(); }
	ClingTypedScriptAssets::FIncludeEdit Includes(const FString& Old, const FString& Updated) const;
	TArray<TSharedPtr<FClingScriptSuggestion>> Suggest(const FString& BeforeCaret, const FString& Document,
		const FClingScriptDocument& Local, bool bBrowse, const FString& Filter);
private:
	TArray<FClingScriptSymbol> Symbols;
	TMap<FString, TArray<FClingScriptSymbol>> PlainMembers;
	TMultiMap<FString, FString> Headers;
	TArray<FSoftObjectPath> LegacyAssets;
	ClingTypedScriptAssets::FScriptHeaderIndex FileHeaders;
	FString Generation;
	FString LocalHeader;
	uint64 Revision = 0;

	void AddType(const FString& Type, const FString& Header);
	void AddAsset(const FString& Name, const FString& Header, const FString& Metadata);
	void AddNativeType(UStruct* Type, const FString& Source);
};
