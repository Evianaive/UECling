// Copyright 2027 Evianaive
// SPDX-License-Identifier: Apache-2.0

#include "Asset/ClingScriptClassFilter.h"

#include "Asset/ClingPropertySpecifiers.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Blueprint/BlueprintSupport.h"
#include "ClingScriptBlueprint.h"
#include "Dom/JsonObject.h"
#include "EdGraphSchema_K2.h"
#include "Misc/PackageName.h"
#include "Serialization/JsonSerializer.h"

bool FClingScriptClassFilter::Supports(const FEdGraphPinType& Pin, FName Key)
{
	if (Key != TEXT("AllowedClasses") && Key != TEXT("DisallowedClasses") && Key != TEXT("MetaClass")) return false;
	if (Pin.PinCategory != UEdGraphSchema_K2::PC_Struct) return false;
	const auto* Struct = Pin.PinSubCategoryObject.Get();
	return Struct && (Struct->GetFName() == TEXT("SoftObjectPath") || Struct->GetFName() == TEXT("SoftClassPath"));
}

namespace
{
bool GetScriptFilterClass(const UClingScriptBlueprint* Asset, FString& Type, FString& Path)
{
	const UClass* Class = IsValid(Asset) ? Asset->GeneratedClass.Get() : nullptr;
	if (!IsValid(Class) || !Asset->bNativeMethod || !Asset->ParentClass || Class->ClassGeneratedBy != Asset ||
		Class->HasAnyClassFlags(CLASS_NewerVersionExists) || Class->GetOutermost() != Asset->GetOutermost()) return false;
	Type = FString(Asset->ParentClass->GetPrefixCPP()) + Asset->GetName();
	Path = Class->GetPathName();
	return true;
}
}

TArray<FClingScriptClassFilter::FEntry> FClingScriptClassFilter::Matches(const FString& TypeOrPackage)
{
	if (!bIndexed)
	{
		FAssetRegistryModule::GetRegistry().GetAssetsByClass(UClingScriptBlueprint::StaticClass()->GetClassPathName(), Assets);
		bIndexed = true;
	}
	// A class name in a declaration needs only its own tags. Decode the full
	// set of published prefixes only when presenting the list in Details.
	const bool bPackage = TypeOrPackage.StartsWith(TEXT("/"));
	const FName Name = bPackage ? FName(*TypeOrPackage) : FName(*TypeOrPackage.Mid(1));
	TArray<FEntry> Entries;
	for (const auto& Data : Assets)
	{
		if (!TypeOrPackage.IsEmpty() && (bPackage ? Data.PackageName : Data.AssetName) != Name) continue;
		FEntry Entry;
		Entry.Package = Data.PackageName.ToString();
		Entry.ObjectPath = Data.GetSoftObjectPath().ToString();
		if (Entry.Package.StartsWith(TEXT("/Temp/")) || Entry.Package.StartsWith(TEXT("/Engine/Transient")) ||
			FPackageName::GetShortName(Entry.Package) != Data.AssetName.ToString()) continue;
		if (const auto* Peer = Cast<UClingScriptBlueprint>(Data.FastGetAsset(false)))
		{
			if (Peer->MethodDocument.IsEmpty() || !GetScriptFilterClass(Peer, Entry.Type, Entry.ClassPath)) continue;
		}
		else
		{
			// Use the two saved tags. Building a dropdown must not open other assets.
			const auto Generated = Data.GetTagValueRef<FAssetRegistryExportPath>(FBlueprintTags::GeneratedClassPath).ToTopLevelAssetPath();
			if (Generated.IsNull() || Generated.GetPackageName() != Data.PackageName) continue;
			FString API, Prefix;
			TSharedPtr<FJsonObject> Root;
			if (!Data.GetTagValue(GET_MEMBER_NAME_CHECKED(UClingScriptBlueprint, PublishedScriptAPI), API) ||
				!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(API), Root) || !Root.IsValid() ||
				!Root->TryGetStringField(TEXT("prefix"), Prefix) || (Prefix != TEXT("U") && Prefix != TEXT("A"))) continue;
			Entry.Type = Prefix + Data.AssetName.ToString();
			Entry.ClassPath = Generated.ToString();
		}
		if (TypeOrPackage.IsEmpty() || (bPackage ? Entry.Package : Entry.Type) == TypeOrPackage)
			Entries.Add(MoveTemp(Entry));
	}
	return Entries;
}

TMap<FString, FString> FClingScriptClassFilter::Choices(TMap<FString, FString>* ObjectPaths)
{
	if (ObjectPaths) ObjectPaths->Reset();
	const auto Entries = Matches();
	TMap<FString, int32> Counts;
	for (const auto& Entry : Entries) ++Counts.FindOrAdd(Entry.Type);
	TMap<FString, FString> Result;
	for (const auto& Entry : Entries)
	{
		const bool bUnique = Counts.FindChecked(Entry.Type) == 1 &&
			!FindFirstObject<UClass>(*Entry.Type, EFindFirstObjectOptions::NativeFirst);
		const FString& Label = bUnique ? Entry.Type : Entry.Package;
		Result.Add(Label, Entry.ClassPath);
		if (ObjectPaths) ObjectPaths->Add(Label, Entry.ObjectPath);
	}
	Result.KeySort([](const FString& A, const FString& B) { return A < B; });
	return Result;
}

bool FClingScriptClassFilter::ResolveOne(FString& Token, const TMap<FString, FString>& VisibleClasses, FString& Error)
{
	// A content browser object path names the asset, while a property filter
	// needs its generated UClass. Resolve the object, never append "_C".
	if (Token.Contains(TEXT("..")) || Token.Contains(TEXT("\\")))
	{
		Error = TEXT("Use a mounted object path such as /Game/Items/BP_Item.BP_Item, not a filesystem path: ") + Token;
		return false;
	}
	if (Token.StartsWith(TEXT("/Script/"))) return true;
	const bool bPackage = Token.StartsWith(TEXT("/"));
	if (bPackage)
	{
		FString Package, Object;
		if (Token.Split(TEXT("."), &Package, &Object))
		{
			if (Package.Len() >= NAME_SIZE || Object.IsEmpty() || Object.Contains(TEXT(".")))
			{
				Error = TEXT("Invalid object path: ") + Token;
				return false;
			}
			const auto Scripts = Matches(Package);
			if (Scripts.IsEmpty())
			{
				// Native and ordinary Blueprint class paths already name classes.
				if (Object != FPackageName::GetShortName(Package) || Object.EndsWith(TEXT("_C"))) return true;
				Error = TEXT("Unknown Script Blueprint asset: ") + Token;
				return false;
			}
			for (const auto& Script : Scripts)
			{
				if (Token == Script.ClassPath) return true;
				if (Token == Script.ObjectPath)
				{
					Token = Script.ClassPath;
					return true;
				}
			}
			Error = TEXT("Expected the Script Blueprint object path ") + Scripts[0].ObjectPath;
			return false;
		}
	}
	if (!bPackage && !Token.StartsWith(TEXT("U"), ESearchCase::CaseSensitive) && !Token.StartsWith(TEXT("A"), ESearchCase::CaseSensitive))
		return true;
	if (const auto* Imported = VisibleClasses.Find(Token))
	{
		FString Type, Path;
		if (!GetScriptFilterClass(FindObject<UClingScriptBlueprint>(nullptr, **Imported), Type, Path) || Type != Token)
		{
			Error = TEXT("No generated class for Script Blueprint ") + Token;
			return false;
		}
		Token = MoveTemp(Path);
		return true;
	}
	if (Token.Len() >= NAME_SIZE)
	{
		Error = TEXT("Class name or package is too long.");
		return false;
	}
	if (!bPackage && (Token.Contains(TEXT(".")) || FindFirstObject<UClass>(*Token, EFindFirstObjectOptions::NativeFirst))) return true;
	const auto Candidates = Matches(Token);
	if (Candidates.Num() > 1)
	{
		Error = TEXT("Ambiguous Script Blueprint ") + Token + TEXT(". Choose a package: ") +
			Candidates[0].Package + TEXT(" or ") + Candidates[1].Package;
		return false;
	}
	if (Candidates.IsEmpty())
	{
		Error = TEXT("Unknown Script Blueprint class '") + Token + TEXT("'. Select a published class or provide a full UE class path.");
		return false;
	}
	Token = Candidates[0].ClassPath;
	return true;
}

bool FClingScriptClassFilter::Resolve(const FEdGraphPinType& Pin, FClingPropertySpecifiers& Property,
	const TMap<FString, FString>& VisibleClasses, FString& Error)
{
	Property.ResolvedClassFilters.Reset();
	for (const auto& Pair : Property.Metadata)
	{
		if (!Supports(Pin, Pair.Key) || Pair.Value.IsEmpty()) continue;
		TArray<FString> Tokens;
		Pair.Value.ParseIntoArrayWS(Tokens, TEXT(","), true);
		if (Tokens.IsEmpty() || (Pair.Key == TEXT("MetaClass") && Tokens.Num() != 1))
		{
			Error = Pair.Key.ToString() + TEXT(" requires ") + (Pair.Key == TEXT("MetaClass") ? TEXT("one class.") : TEXT("a class list."));
			return false;
		}
		bool bChanged = false;
		for (auto& Token : Tokens)
		{
			const FString Original = Token;
			if (!ResolveOne(Token, VisibleClasses, Error))
			{
				Error = Pair.Key.ToString() + TEXT(": ") + Error;
				return false;
			}
			bChanged |= Token != Original;
		}
		if (bChanged) Property.ResolvedClassFilters.Add(Pair.Key, FString::Join(Tokens, TEXT(",")));
	}
	return true;
}
