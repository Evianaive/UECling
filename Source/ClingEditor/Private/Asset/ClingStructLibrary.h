#pragma once

#include "CoreMinimal.h"

// Each asset owns its own functions. Replacing a section never publishes
// unsaved edits from other assets or requires loading them into the Editor.
struct FClingStructLibrary
{
	static constexpr const TCHAR* Stem = TEXT("ClingScriptStructLibrary");
	static constexpr const TCHAR* Prefix = TEXT("Scripts/UEClingGenerated/ClingScriptStructLibrary");
	static constexpr const TCHAR* Group = TEXT("\n    // UECling struct ");
	static FGuid Owner() { return FGuid(0x75da6ec0, 0xba224636, 0x9c186342, 0x9a30714a); }

	struct FSection
	{
		FString Include;
		FString Methods;
	};
	TMap<FString, FSection> Sections;

	FString Render() const
	{
		TArray<FString> Ids;
		Sections.GetKeys(Ids);
		Ids.Sort();
		FString Result(TEXT("#pragma once\n#include \"CoreMinimal.h\"\n#include \"Kismet/BlueprintFunctionLibrary.h\"\n"));
		for (const auto& Id : Ids)
			Result += TEXT("#include \"") + Sections.FindChecked(Id).Include + TEXT("\"\n");
		Result += TEXT("#include \"ClingScriptStructLibrary.generated.h\"\n\n")
			TEXT("UCLASS()\nclass UClingScriptStructLibrary : public UBlueprintFunctionLibrary\n")
			TEXT("{\n    GENERATED_BODY()\n\npublic:\n");
		for (const auto& Id : Ids)
		{
			const auto& Section = Sections.FindChecked(Id);
			Result += Group + Id + TEXT(" ") + Section.Include + TEXT("\n") + Section.Methods;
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
			FString Key, Id;
			FSection Section;
			FGuid Parsed;
			if (!Blocks[I].Split(TEXT("\n"), &Key, &Section.Methods) ||
				!Key.Split(TEXT(" "), &Id, &Section.Include) || !FGuid::ParseExact(Id, EGuidFormats::Digits, Parsed) ||
				!Parsed.IsValid() || Sections.Contains(Id) || Section.Methods.IsEmpty() ||
				!Section.Include.StartsWith(TEXT("Game/")) || !Section.Include.EndsWith(TEXT(".h")) ||
				Section.Include.Contains(TEXT("..")) || Section.Include.Contains(TEXT("\""))) return false;
			Sections.Add(Id, MoveTemp(Section));
		}
		return Render().Equals(Body, ESearchCase::CaseSensitive);
	}
};
