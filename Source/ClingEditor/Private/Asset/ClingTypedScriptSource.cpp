#include "Asset/ClingTypedScriptSource.h"

#include "Asset/ClingScriptStruct.h"
#include "ClingFileScriptWorkspace.h"
#include "Containers/StringConv.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Crc.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#endif

#define LOCTEXT_NAMESPACE "ClingTypedScriptSource"

namespace ClingTypedScriptAssets
{
bool IsScriptSourceFile(const FString& Path)
{
	const FString Ext = FPaths::GetExtension(Path).ToLower();
	return (Ext == TEXT("h") || Ext == TEXT("cpp") || Ext == TEXT("hpp") || Ext == TEXT("inl"))
		&& !Path.EndsWith(TEXT(".generated.h")) && !Path.EndsWith(TEXT(".generated.cpp")) && !Path.EndsWith(TEXT(".gen.cpp"));
}

TArray<FString> FindScriptSourceFiles(const FString& Directory)
{
	TArray<FString> Files;
	IPlatformFile& Platform = FPlatformFileManager::Get().GetPlatformFile();
	TArray<FString> Pending{FPaths::ConvertRelativePathToFull(Directory)};
	while (!Pending.IsEmpty())
	{
		const FString Folder = Pending.Pop();
		if (Platform.IsSymlink(*Folder) == ESymlinkResult::Symlink) continue;
		IFileManager::Get().IterateDirectory(*Folder, [&](const TCHAR* Name, bool bDirectory)
		{
			if (bDirectory)
			{
				Pending.Add(Name);
			}
			else if (IsScriptSourceFile(Name) && Platform.IsSymlink(Name) != ESymlinkResult::Symlink)
			{
				Files.Add(Name);
			}
			return true;
		});
	}
	Files.Sort();
	return Files;
}

namespace
{
bool CheckSourcePath(const FString& RelativePath, FString& OutAbsolute, FText& OutError)
{
	FString Path = RelativePath;
	FPaths::NormalizeFilename(Path);
	if (!FPaths::IsRelative(Path) || Path.Contains(TEXT(":")) || !FPaths::ValidatePath(Path) || !IsScriptSourceFile(Path))
	{
		OutError = FText::Format(LOCTEXT("BadPath", "Choose a project-relative .h, .cpp, .hpp or .inl source file. Invalid path: {0}"), FText::FromString(RelativePath));
		return false;
	}
	const FString Project = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	OutAbsolute = FPaths::ConvertRelativePathToFull(Project, Path);
	if (!FPaths::IsUnderDirectory(OutAbsolute, Project))
	{
		OutError = FText::Format(LOCTEXT("OutsideProject", "Source path is outside the project: {0}"), FText::FromString(RelativePath));
		return false;
	}
	IPlatformFile& Platform = FPlatformFileManager::Get().GetPlatformFile();
	for (FString Child = OutAbsolute; !FPaths::IsSamePath(Child, Project) && FPaths::IsUnderDirectory(Child, Project);
		Child = FPaths::GetPath(Child))
	{
		if (Platform.IsSymlink(*Child) == ESymlinkResult::Symlink)
		{
			OutError = FText::Format(LOCTEXT("SymlinkSource", "Script source paths must stay inside the project without symbolic links: {0}"), FText::FromString(RelativePath));
			return false;
		}
	}
	return true;
}

bool ReadSavedBytes(const FString& Path, TArray<uint8>& OutBytes, bool& bOutExists, FText& OutError)
{
	IFileManager& Files = IFileManager::Get();
	bOutExists = Files.FileExists(*Path);
	if (bOutExists ? !FFileHelper::LoadFileToArray(OutBytes, *Path) : Files.DirectoryExists(*Path))
	{
		OutError = FText::Format(LOCTEXT("ReadFailed", "Could not read script source: {0}"), FText::FromString(Path));
		return false;
	}
	return true;
}

bool WasSourceChanged(const FSource& Source, const FString& Path, FText& OutError)
{
	TArray<uint8> CurrentBytes;
	bool bExists = false;
	if (!ReadSavedBytes(Path, CurrentBytes, bExists, OutError))
	{
		return true;
	}
	if (bExists != Source.bExists || CurrentBytes != Source.SavedBytes)
	{
		OutError = FText::Format(LOCTEXT("ExternalEdit", "{0} changed on disk. Keep or copy your edits, then reload the file before saving."),
			FText::FromString(Source.RelativePath));
		return true;
	}
	return false;
}

void NormalizeLineBreaks(FString& Text)
{
	Text.ReplaceInline(TEXT("\r\n"), TEXT("\n"), ESearchCase::CaseSensitive);
	Text.ReplaceInline(TEXT("\r"), TEXT("\n"), ESearchCase::CaseSensitive);
}

// The reflection compatibility key includes the exact source outside supported
// edits. Do not convert an untouched LF line in a CRLF header or vice versa.
FString ToFileText(const FSource& Source)
{
	FString Text = Source.Text;
	NormalizeLineBreaks(Text);
	if (Source.SavedBytes.IsEmpty())
	{
		return Text;
	}
	FString Original;
	FFileHelper::BufferToString(Original, Source.SavedBytes.GetData(), Source.SavedBytes.Num());
	if (!Original.Contains(TEXT("\r")))
	{
		return Text;
	}
	TArray<const TCHAR*> Endings;
	for (int32 I = 0; I < Original.Len(); ++I)
	{
		if (Original[I] == TEXT('\r'))
		{
			const bool bPair = I + 1 < Original.Len() && Original[I + 1] == TEXT('\n');
			Endings.Add(bPair ? TEXT("\r\n") : TEXT("\r"));
			I += bPair ? 1 : 0;
		}
		else if (Original[I] == TEXT('\n'))
		{
			Endings.Add(TEXT("\n"));
		}
	}
	// Preserve line positions for replacements. For insertions/deletions,
	// align the remaining suffix with the original after the common prefix.
	int32 SameLines = 0, NewBreaks = 0;
	bool bSamePrefix = true;
	for (int32 I = 0; I < Text.Len(); ++I)
	{
		bSamePrefix = bSamePrefix && I < Source.SavedText.Len() && Text[I] == Source.SavedText[I];
		if (Text[I] == TEXT('\n'))
		{
			++NewBreaks;
			SameLines += bSamePrefix ? 1 : 0;
		}
	}
	FString Result;
	Result.Reserve(Text.Len() + NewBreaks);
	int32 Line = 0;
	for (int32 I = 0; I < Text.Len(); ++I)
	{
		if (Text[I] == TEXT('\n'))
		{
			const int32 Previous = Line < SameLines ? Line : Line + Endings.Num() - NewBreaks;
			Result += Endings[Line >= SameLines && Previous < SameLines ? 0 : Previous];
			++Line;
		}
		else
		{
			Result.AppendChar(Text[I]);
		}
	}
	return Result;
}

bool PublishSource(FString Temporary, FString Destination, bool bReplace)
{
#if PLATFORM_WINDOWS
	FPaths::MakePlatformFilename(Temporary);
	FPaths::MakePlatformFilename(Destination);
	const DWORD Flags = MOVEFILE_WRITE_THROUGH | (bReplace ? MOVEFILE_REPLACE_EXISTING : 0);
	return ::MoveFileExW(*Temporary, *Destination, Flags) != 0;
#else
	return IFileManager::Get().Move(*Destination, *Temporary, bReplace, false, false);
#endif
}
}

bool MakeProjectRelativeSourcePath(const FString& Path, const FString& BaseDirectory, FString& OutRelative)
{
	FString Relative = FPaths::ConvertRelativePathToFull(BaseDirectory, Path);
	FString Project = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	FPaths::NormalizeDirectoryName(Project);
	Project.AppendChar(TEXT('/'));
	if (Path.IsEmpty() || !FPaths::IsUnderDirectory(Relative, Project) || !FPaths::MakePathRelativeTo(Relative, *Project))
	{
		return false;
	}
	FText Error;
	FString Absolute;
	if (!CheckSourcePath(Relative, Absolute, Error))
	{
		return false;
	}
	OutRelative = MoveTemp(Relative);
	return true;
}

bool LoadSource(const FString& RelativePath, FSource& OutSource, FText& OutError)
{
	FString Path;
	FSource Source;
	if (!CheckSourcePath(RelativePath, Path, OutError) || !ReadSavedBytes(Path, Source.SavedBytes, Source.bExists, OutError))
	{
		return false;
	}
	Source.RelativePath = RelativePath;
	if (!Source.SavedBytes.IsEmpty())
	{
		FFileHelper::BufferToString(Source.Text, Source.SavedBytes.GetData(), Source.SavedBytes.Num());
		NormalizeLineBreaks(Source.Text);
	}
	Source.SavedText = Source.Text;
	OutSource = MoveTemp(Source);
	return true;
}

bool MakeStarter(const FString& AssetName, TArray<FSource>& OutSources, FText& OutError, bool bActor)
{
	// A draft belongs to the editor buffer until an explicit save.
	if (!OutSources.IsEmpty() || FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json")))
	{
		OutError = LOCTEXT("ManualSources", "Select the project's script files in Details.");
		return false;
	}
	const FString Folder = FPaths::ProjectDir() / ClingFileScripts::SourceDirectory();
	TArray<FString> Existing;
	IFileManager::Get().FindFilesRecursive(Existing, *Folder, TEXT("*.h"), true, false);
	if (Existing.ContainsByPredicate([](const FString& File)
	{
		FString Text;
		return ClingFileScripts::ReadScriptHeader(File, Text);
	}))
	{
		OutError = FText::Format(LOCTEXT("ExistingScript", "This project already has reflected headers in {0}. Select the header and its implementation in Details."),
			FText::FromString(ClingFileScripts::SourceDirectory()));
		return false;
	}
	FString Stem = TEXT("Script");
	for (const TCHAR Character : AssetName)
	{
		if ((Character >= 'A' && Character <= 'Z') || (Character >= 'a' && Character <= 'z') ||
			(Character >= '0' && Character <= '9') || Character == '_')
		{
			Stem.AppendChar(Character);
		}
	}
	if (Stem.Len() == 6 || Stem.Len() > 80 || Stem.Len() != AssetName.Len() + 6)
	{
		Stem = FString::Printf(TEXT("Script_%08X"), FCrc::StrCrc32(*AssetName));
	}
	FSource Header, Body;
	const FString Prefix = ClingFileScripts::SourceDirectory() / Stem;
	if (!LoadSource(Prefix + TEXT(".h"), Header, OutError) || !LoadSource(Prefix + TEXT(".cpp"), Body, OutError))
	{
		return false;
	}
	if (Header.bExists || Body.bExists)
	{
		OutError = LOCTEXT("StarterCollision", "A script file with this name already exists. Select it in Details.");
		return false;
	}
	const TCHAR* Includes = bActor
		? TEXT("#include \"CoreMinimal.h\"\n#include \"GameFramework/Actor.h\"")
		: TEXT("#include \"UObject/Object.h\"\n#include \"UObject/UObjectGlobals.h\"");
	const FString ClassName = (bActor ? TEXT("A") : TEXT("U")) + Stem;
	const TCHAR* BaseClass = bActor ? TEXT("AActor") : TEXT("UObject");
	Header.Text = FString::Printf(TEXT("#pragma once\n\n%s\n#include \"%s.generated.h\"\n\n")
		TEXT("UCLASS(BlueprintType, Blueprintable)\nclass %s : public %s\n{\n    GENERATED_BODY()\npublic:\n")
		TEXT("    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = \"Script\")\n    int32 Value = 7;\n\n")
		TEXT("    UFUNCTION(BlueprintCallable, Category = \"Script\")\n    int32 Compute(int32 Delta) const;\n};\n"),
		Includes, *Stem, *ClassName, BaseClass);
	Body.Text = FString::Printf(TEXT("#include \"%s.h\"\n\nint32 %s::Compute(int32 Delta) const\n{\n    return Value + Delta;\n}\n"),
		*Stem, *ClassName);
	OutSources.Add(MoveTemp(Header));
	OutSources.Add(MoveTemp(Body));
	return true;
}

bool FSource::IsStructMirror() const
{
	return SavedText.StartsWith(UClingScriptStruct::HeaderMarker, ESearchCase::CaseSensitive);
}

bool SaveSources(TArray<FSource>& Sources, FText& OutError, ESourceWriter Writer)
{
	struct FPendingWrite
	{
		int32 SourceIndex;
		FString Path;
		FString Temporary;
		TArray<uint8> Bytes;
	};
	TArray<FPendingWrite> Writes;
	ON_SCOPE_EXIT
	{
		for (const FPendingWrite& Write : Writes)
		{
			if (!Write.Temporary.IsEmpty())
			{
				IFileManager::Get().Delete(*Write.Temporary, false, false, true);
			}
		}
	};
	TSet<FString> Destinations;
	for (int32 Index = 0; Index < Sources.Num(); ++Index)
	{
		const FSource& Source = Sources[Index];
		if (!Source.IsModified())
		{
			continue;
		}
		// The asset generator checks the owner GUID and original checksum
		// before staging writes. A file editor never owns that transaction.
		if (Writer == ESourceWriter::Editor && Source.IsStructMirror())
		{
			OutError = FText::Format(LOCTEXT("StructMirror", "{0} is generated. Edit the Script Struct asset instead."),
				FText::FromString(Source.RelativePath));
			return false;
		}
		FString Path;
		if (!CheckSourcePath(Source.RelativePath, Path, OutError) || WasSourceChanged(Source, Path, OutError))
		{
			return false;
		}
		const FString PathKey = Path.ToLower();
		if (Destinations.Contains(PathKey))
		{
			OutError = FText::Format(LOCTEXT("DuplicateSource", "More than one editor buffer points to {0}."), FText::FromString(Source.RelativePath));
			return false;
		}
		Destinations.Add(PathKey);
		Writes.Add({Index, MoveTemp(Path), {}, {}});
	}
	for (FPendingWrite& Write : Writes)
	{
		const FString Directory = FPaths::GetPath(Write.Path);
		const FSource& Source = Sources[Write.SourceIndex];
		constexpr uint8 Bom[] = {0xef, 0xbb, 0xbf};
		if (Source.SavedBytes.Num() >= 3 && FMemory::Memcmp(Source.SavedBytes.GetData(), Bom, 3) == 0)
		{
			Write.Bytes.Append(Bom, 3);
		}
		const FString FileText = ToFileText(Source);
		const FTCHARToUTF8 Utf8(*FileText, FileText.Len());
		Write.Bytes.Append(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
		if (!IFileManager::Get().DirectoryExists(*Directory) && !IFileManager::Get().MakeDirectory(*Directory, true))
		{
			OutError = FText::Format(LOCTEXT("CreateSourceDirFailed", "Could not create script source directory: {0}"), FText::FromString(Directory));
			return false;
		}
		Write.Temporary = FPaths::CreateTempFilename(*Directory, TEXT("UEClingScript-"), TEXT(".tmp"));
		if (!FFileHelper::SaveArrayToFile(Write.Bytes, *Write.Temporary))
		{
			OutError = FText::Format(LOCTEXT("StageSourceFailed", "Could not prepare the source save for {0}."), FText::FromString(Source.RelativePath));
			return false;
		}
	}
	for (FPendingWrite& Write : Writes)
	{
		FSource& Source = Sources[Write.SourceIndex];
		FString VerifiedPath;
		if (!CheckSourcePath(Source.RelativePath, VerifiedPath, OutError) || WasSourceChanged(Source, VerifiedPath, OutError))
		{
			return false;
		}
		if (!PublishSource(Write.Temporary, VerifiedPath, Source.bExists))
		{
			OutError = FText::Format(LOCTEXT("SaveSourceFailed", "Could not save script source {0}. Check that it is writable."), FText::FromString(Source.RelativePath));
			return false;
		}
		Write.Temporary.Reset();
		Source.bExists = true;
		NormalizeLineBreaks(Source.Text);
		Source.SavedText = Source.Text;
		Source.SavedBytes = MoveTemp(Write.Bytes);
	}
	if (!Writes.IsEmpty())
	{
		TMap<FString, TArray<uint8>> Published;
		for (const FPendingWrite& Write : Writes)
		{
			Published.Add(FPaths::ConvertRelativePathToFull(Write.Path), Sources[Write.SourceIndex].SavedBytes);
		}
		ClingFileScripts::RequestSavedBuild(MoveTemp(Published));
	}
	return true;
}
}

#undef LOCTEXT_NAMESPACE
