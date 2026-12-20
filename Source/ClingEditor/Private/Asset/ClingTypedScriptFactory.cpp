#include "Asset/ClingTypedScriptFactory.h"

#include "Asset/ClingTypedScriptAsset.h"
#include "Asset/ClingTypedScriptSource.h"
#include "ClingFileScriptWorkspace.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace
{
void UseProjectSources(UClingTypedScriptAsset& Asset)
{
	if (!FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json")))
	{
		// Saved may be stale or the first build may still be running. Work
		// directly from the project, even on a fresh checkout.
		const FString Folder = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("Scripts"));
		TArray<FString> Files;
		IFileManager::Get().FindFilesRecursive(Files, *Folder, TEXT("*.h"), true, false);
		Files.Sort();
		FString Header;
		int32 BestRank = MAX_int32;
		for (const FString& File : Files)
		{
			FString Text;
			FString Relative;
			if (ClingTypedScriptAssets::MakeProjectRelativeSourcePath(File, Folder, Relative) &&
				FFileHelper::LoadFileToString(Text, *File) && Text.Contains(FPaths::GetBaseFilename(File) + TEXT(".generated.h\"")))
			{
				// Match the automatic compiler's preference. A wholly inline
				// script or a struct definition has no implementation tab.
				const int32 Kind = Text.Contains(TEXT("UCLASS")) ? 0 : Text.Contains(TEXT("USTRUCT")) ? 1 : 2;
				const int32 Rank = Kind * 2 + (FPaths::FileExists(FPaths::ChangeExtension(File, TEXT("cpp"))) ? 0 : 1);
				if (Rank < BestRank)
				{
					Header = Relative;
					BestRank = Rank;
				}
				if (BestRank == 0) break;
			}
		}
		if (!Header.IsEmpty())
		{
			Asset.HeaderPath = Header;
			const FString Implementation = FPaths::ChangeExtension(Header, TEXT("cpp"));
			if (FPaths::FileExists(FPaths::ProjectDir() / Implementation))
			{
				Asset.ImplementationPaths.Add(Implementation);
			}
			Files.Reset();
			IFileManager::Get().FindFilesRecursive(Files, *Folder, TEXT("*.cpp"), true, false);
			Files.Sort();
			for (const FString& File : Files)
			{
				FString Relative;
				if (!File.EndsWith(TEXT(".generated.cpp")) &&
					ClingTypedScriptAssets::MakeProjectRelativeSourcePath(File, Folder, Relative))
				{
					Asset.ImplementationPaths.AddUnique(Relative);
				}
			}
		}
		return;
	}
	const FString ProfileFile = ClingFileScripts::GetProfilePath();
	FString ProfileText;
	TSharedPtr<FJsonObject> Profile;
	if (!FFileHelper::LoadFileToString(ProfileText, *ProfileFile)
		|| !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(ProfileText), Profile) || !Profile.IsValid())
	{
		return;
	}
	const TArray<TSharedPtr<FJsonValue>>* TypedHeaders = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* ObjectEntries = nullptr;
	if (!Profile->TryGetArrayField(TEXT("typed_headers"), TypedHeaders) || TypedHeaders->IsEmpty()
		|| !Profile->TryGetArrayField(TEXT("objects"), ObjectEntries))
	{
		return;
	}
	const TSharedPtr<FJsonObject>* TypedHeader = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* ReferencedObjectIds = nullptr;
	FString HeaderFile;
	if (!(*TypedHeaders)[0]->TryGetObject(TypedHeader) || !(*TypedHeader)->TryGetStringField(TEXT("header"), HeaderFile)
		|| !(*TypedHeader)->TryGetArrayField(TEXT("objects"), ReferencedObjectIds))
	{
		return;
	}
	FString RelativeDirectory;
	Profile->TryGetStringField(TEXT("directory"), RelativeDirectory);
	const FString Directory = FPaths::ConvertRelativePathToFull(FPaths::GetPath(ProfileFile), RelativeDirectory);
	ClingTypedScriptAssets::MakeProjectRelativeSourcePath(HeaderFile, Directory, Asset.HeaderPath);

	TMap<FString, FString> SourcesById;
	for (const TSharedPtr<FJsonValue>& Entry : *ObjectEntries)
	{
		const TSharedPtr<FJsonObject>* Object = nullptr;
		FString Id;
		FString Source;
		if (Entry->TryGetObject(Object) && (*Object)->TryGetStringField(TEXT("id"), Id)
			&& (*Object)->TryGetStringField(TEXT("source"), Source))
		{
			SourcesById.Add(MoveTemp(Id), MoveTemp(Source));
		}
	}
	for (const TSharedPtr<FJsonValue>& Entry : *ReferencedObjectIds)
	{
		FString Id;
		if (!Entry->TryGetString(Id))
		{
			continue;
		}
		FString RelativePath;
		const FString* Source = SourcesById.Find(Id);
		if (Source && ClingTypedScriptAssets::MakeProjectRelativeSourcePath(*Source, Directory, RelativePath)
			&& FPaths::GetExtension(RelativePath).Equals(TEXT("cpp"), ESearchCase::IgnoreCase))
		{
			Asset.ImplementationPaths.AddUnique(MoveTemp(RelativePath));
		}
	}
}
}

UClingTypedScriptFactory::UClingTypedScriptFactory()
{
	SupportedClass = UClingTypedScriptAsset::StaticClass();
	bCreateNew = true;
	bEditAfterNew = true;
}

UObject* UClingTypedScriptFactory::FactoryCreateNew(UClass* InClass, UObject* InParent, FName InName, EObjectFlags Flags,
	UObject* Context, FFeedbackContext* Warn)
{
	UClingTypedScriptAsset* Asset = NewObject<UClingTypedScriptAsset>(InParent, InClass, InName, Flags);
	UseProjectSources(*Asset);
	return Asset;
}
