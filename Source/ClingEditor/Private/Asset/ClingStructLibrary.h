#pragma once

#include "CoreMinimal.h"
#include "ClingFileScriptWorkspace.h"

// Each asset owns its own functions. Replacing a section never publishes
// unsaved edits from other assets or requires loading them into the Editor.
struct FClingStructLibrary
{
	static constexpr const TCHAR* Stem = TEXT("ClingScriptStructLibrary");
	static FString Prefix() { return ClingFileScripts::SourceDirectory() / TEXT("UEClingGenerated/ClingScriptStructLibrary"); }
	static constexpr const TCHAR* Group = TEXT("\n    // UECling struct ");
	static FGuid Owner() { return FGuid(0x75da6ec0, 0xba224636, 0x9c186342, 0x9a30714a); }

	struct FSection
	{
		FString Include;
		FString Methods;
		// Method-only types may have no nodes of their own. Their complete
		// definitions are needed by the wrapper bodies and generated thunks.
		TArray<FString> SignatureIncludes;
	};
	TMap<FString, FSection> Sections;

	FString Render() const
	{
		TArray<FString> Ids;
		Sections.GetKeys(Ids);
		Ids.Sort();
		FString Result(TEXT("#pragma once\n#include \"CoreMinimal.h\"\n#include \"Kismet/BlueprintFunctionLibrary.h\"\n"));
		TSet<FString> Included;
		for (const auto& Id : Ids)
		{
			const FString& Header = Sections.FindChecked(Id).Include;
			Included.Add(Header);
			Result += TEXT("#include \"") + Header + TEXT("\"\n");
		}
		TArray<FString> Extra;
		for (const auto& Id : Ids)
		{
			for (const FString& Header : Sections.FindChecked(Id).SignatureIncludes)
			{
				if (Included.Contains(Header)) continue;
				Included.Add(Header);
				Extra.Add(Header);
			}
		}
		Extra.Sort();
		for (const FString& Header : Extra)
			Result += TEXT("#include \"") + Header + TEXT("\"\n");
		Result += TEXT("#include \"ClingScriptStructLibrary.generated.h\"\n\n")
			TEXT("UCLASS()\nclass UClingScriptStructLibrary : public UBlueprintFunctionLibrary\n")
			TEXT("{\n    GENERATED_BODY()\n\npublic:\n");
		for (const auto& Id : Ids)
		{
			const auto& Section = Sections.FindChecked(Id);
			Result += Group + Id + TEXT(" ") + Section.Include;
			for (const FString& Header : Section.SignatureIncludes) Result += TEXT("\t") + Header;
			Result += TEXT("\n") + Section.Methods;
		}
		return Result + TEXT("};\n");
	}

	// The caller checks the same ownership stamp as for the mirrored headers.
	// Also require a lossless parse, so an unfamiliar format is never rewritten.
	bool Restore(const FString& Body)
	{
		Sections.Reset();
		FString Contents = Body;
		if (!Contents.RemoveFromEnd(TEXT("};\n"), ESearchCase::CaseSensitive)) return false;
		TArray<FString> Blocks;
		Contents.ParseIntoArray(Blocks, Group, false);
		for (int32 I = 1; I < Blocks.Num(); ++I)
		{
			FString Key, Id, Headers;
			FSection Section;
			FGuid Parsed;
			if (!Blocks[I].Split(TEXT("\n"), &Key, &Section.Methods) ||
				!Key.Split(TEXT(" "), &Id, &Headers) || !FGuid::ParseExact(Id, EGuidFormats::Digits, Parsed) ||
				!Parsed.IsValid() || Sections.Contains(Id) || Section.Methods.IsEmpty()) return false;
			Headers.ParseIntoArray(Section.SignatureIncludes, TEXT("\t"), false);
			if (Section.SignatureIncludes.IsEmpty()) return false;
			for (const FString& Include : Section.SignatureIncludes)
				if (!Include.StartsWith(TEXT("Game/")) || !Include.EndsWith(TEXT(".h")) ||
					Include.Contains(TEXT("..")) || Include.Contains(TEXT("\"")) || Include.Contains(TEXT("\r")) ||
					Include.Contains(TEXT("\\"))) return false;
			Section.Include = MoveTemp(Section.SignatureIncludes[0]);
			Section.SignatureIncludes.RemoveAt(0);
			Sections.Add(Id, MoveTemp(Section));
		}
		return Render().Equals(Body, ESearchCase::CaseSensitive);
	}
};
