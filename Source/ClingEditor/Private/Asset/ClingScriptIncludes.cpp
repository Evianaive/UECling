#include "Asset/ClingScriptIncludes.h"
#include "Asset/ClingScriptStruct.h"
#include "Asset/ClingSlateSymbols.h"
#include "ClingFileScriptWorkspace.h"

#include "Interfaces/IPluginManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

namespace ClingTypedScriptAssets
{
namespace
{
// Public C++ identifiers must match exactly, even on a case-insensitive filesystem.
struct FClingTypeHeaderKeys : TDefaultMapHashableKeyFuncs<FString, FString, false>
{
	static bool Matches(const FString& A, const FString& B) { return A.Equals(B, ESearchCase::CaseSensitive); }
};

struct FPublicTypes
{
	TMap<FString, FString, FDefaultSetAllocator, FClingTypeHeaderKeys> Headers;
	TMap<FString, FString> Owners;
	TSet<FString> Conflicts;

	FPublicTypes()
	{
		// Common Core and Slate types without public UHT declarations.
		Headers.Add(TEXT("FPaths"), TEXT("Misc/Paths.h"));
		Headers.Add(TEXT("FApp"), TEXT("Misc/App.h"));
		Headers.Add(TEXT("FEngineVersion"), TEXT("Misc/EngineVersion.h"));
		Headers.Add(TEXT("FFileHelper"), TEXT("Misc/FileHelper.h"));
		Headers.Add(TEXT("IFileManager"), TEXT("HAL/FileManager.h"));
		Headers.Add(TEXT("FPlatformFileManager"), TEXT("HAL/PlatformFileManager.h"));
		Headers.Add(TEXT("FModuleManager"), TEXT("Modules/ModuleManager.h"));
		Headers.Add(TEXT("FMath"), TEXT("Math/UnrealMathUtility.h"));
		Headers.Add(TEXT("FPlatformTime"), TEXT("HAL/PlatformTime.h"));
		Headers.Add(TEXT("FPlatformMisc"), TEXT("HAL/PlatformMisc.h"));
		Headers.Add(TEXT("FPlatformProcess"), TEXT("HAL/PlatformProcess.h"));
		Headers.Add(TEXT("FSlateApplication"), TEXT("Framework/Application/SlateApplication.h"));
		Headers.Add(TEXT("FSlateUser"), TEXT("Framework/Application/SlateUser.h"));
		Headers.Add(TEXT("SWidget"), TEXT("Widgets/SWidget.h"));
		Headers.Add(TEXT("SCompoundWidget"), TEXT("Widgets/SCompoundWidget.h"));
		Headers.Add(TEXT("SNullWidget"), TEXT("Widgets/SNullWidget.h"));
		for (const auto& Widget : ClingSlate::Widgets) Headers.Add(Widget.Name, Widget.Header);
		Headers.Add(TEXT("TSubclassOf"), TEXT("Templates/SubclassOf.h"));
		Headers.Add(TEXT("TSoftClassPtr"), TEXT("UObject/SoftObjectPtr.h"));
		Headers.Add(TEXT("TSoftObjectPtr"), TEXT("UObject/SoftObjectPtr.h"));
		Headers.Add(TEXT("TObjectPtr"), TEXT("UObject/ObjectPtr.h"));
		Headers.Add(TEXT("TWeakObjectPtr"), TEXT("UObject/WeakObjectPtrTemplates.h"));
		Headers.Add(TEXT("TArray"), TEXT("Containers/Array.h"));
		Headers.Add(TEXT("TMap"), TEXT("Containers/Map.h"));
		Headers.Add(TEXT("TSet"), TEXT("Containers/Set.h"));

		TArray<FString> Rows;
		if (const auto Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling")))
		{
			FFileHelper::LoadFileToStringArray(Rows, *(Plugin->GetBaseDir() / TEXT("UEClingTypeHeaders.tsv")));
		}
		TSet<FString> Duplicates;
		for (const FString& Row : Rows)
		{
			FString Type, Rest, Path, Module;
			if (!Row.Split(TEXT("\t"), &Type, &Rest) || !Rest.Split(TEXT("\t"), &Path, &Module)
				|| Type.IsEmpty() || !Path.EndsWith(TEXT(".h")) || !FPaths::IsRelative(Path)
				|| Path.Contains(TEXT("..")) || Path.Contains(TEXT("\"")) || Path.Contains(TEXT("\\")))
			{
				continue;
			}
			if (const FString* Owner = Owners.Find(Path); Owner && *Owner != Module)
			{
				Duplicates.Add(Path);
			}
			Owners.Add(Path, Module);
			if (const FString* Previous = Headers.Find(Type); Previous && *Previous != Path)
			{
				Conflicts.Add(Type);
			}
			Headers.Add(Type, Path);
		}
		for (const auto& Pair : Headers)
		{
			if (Duplicates.Contains(Pair.Value)) Conflicts.Add(Pair.Key);
		}
	}
};

bool IsIdent(TCHAR C)
{
	return FChar::IsAlnum(C) || C == TEXT('_');
}

struct FReferences
{
	TSet<FString> Types;
	TSet<FString> Declared;
	TSet<FString> Defined;
};

// Only consider unqualified type uses in ordinary C++ text. Leave macro
// bodies, conditional code, declarations, comments and strings to the author.
FReferences References(const FString& Text, TArray<FString>* Tokens = nullptr, const FString& ScriptParent = {},
	bool bScriptBlueprint = false)
{
	FReferences Result;
	const int32 End = Text.Len();
	int32 Depth = 0;
	// Both drafts are scanned on each edit. Keep transient tokens as views of
	// this input and own only the names or completion tokens that escape it.
	const FStringView Source(Text);
	FStringView Last;
	bool bDeclaration = false;
	bool bSubclassArgument = false;
	bool bTypeOperand = false;
	int32 ParenDepth = 0;
	struct FTypeSlot { int32 Depth, Remaining; };
	TArray<FTypeSlot, TInlineAllocator<4>> TypeSlots;
	bool bWidgetOperand = false;
	for (int32 I = 0; I < End; )
	{
		const TCHAR C = Text[I];
		if (FChar::IsWhitespace(C)) { ++I; continue; }
		if (C == TEXT('#') || (C == TEXT('/') && Text[I + 1] == TEXT('/')))
		{
			const int32 Start = I++;
			while (I < End && (Text[I] != TEXT('\n') || Text[I-1] == TEXT('\\') ||
				(I > 1 && Text[I-1] == TEXT('\r') && Text[I-2] == TEXT('\\')))) ++I;
			if (C == TEXT('#'))
			{
				const FString Directive = Text.Mid(Start + 1, I - Start - 1).TrimStart();
				if (Directive.StartsWith(TEXT("if"))) ++Depth;
				if (Directive.StartsWith(TEXT("endif"))) Depth = FMath::Max(0, Depth - 1);
			}
			continue;
		}
		if (C == TEXT('/') && Text[I + 1] == TEXT('*'))
		{
			const int32 Stop = Text.Find(TEXT("*/"), ESearchCase::CaseSensitive, ESearchDir::FromStart, I+2);
			if (Stop == INDEX_NONE) break;
			I = Stop+2;
			continue;
		}
		if (C == TEXT('"') && I > 0 && Text[I-1] == TEXT('R'))
		{
			const int32 Open = Text.Find(TEXT("("), ESearchCase::CaseSensitive, ESearchDir::FromStart, I+1);
			if (Open == INDEX_NONE || Open-I > 17) break;
			const FString Delimiter = TEXT(")") + Text.Mid(I+1, Open-I-1) + TEXT("\"");
			const int32 Close = Text.Find(Delimiter, ESearchCase::CaseSensitive, ESearchDir::FromStart, Open+1);
			if (Close == INDEX_NONE) break;
			I = Close + Delimiter.Len();
			continue;
		}
		if (C == TEXT('"') || C == TEXT('\''))
		{
			++I;
			while (I < End)
			{
				if (Text[I] == TEXT('\\')) { I += 2; continue; }
				if (Text[I++] == C) break;
			}
			continue;
		}
		if (Depth) { ++I; continue; }
		if (!IsIdent(C))
		{
			bDeclaration = false;
			bSubclassArgument = bScriptBlueprint && C == '<' && Last.Equals(TEXT("TSubclassOf"), ESearchCase::CaseSensitive);
			// Reuse the injected argument positions. Nested commas belong to
			// the innermost call only, including in an output expression.
			bWidgetOperand = false;
			if (C == '(')
			{
				++ParenDepth;
				for (const auto& Macro : ClingSlate::Macros)
				{
					if (Macro.TypeArgument < 0 || !Last.Equals(Macro.Name, ESearchCase::CaseSensitive)) continue;
					if (Macro.TypeArgument == 0) bWidgetOperand = true;
					else TypeSlots.Add({ParenDepth, Macro.TypeArgument});
					break;
				}
			}
			else if (C == ',' && !TypeSlots.IsEmpty() && TypeSlots.Last().Depth == ParenDepth)
			{
				if (--TypeSlots.Last().Remaining == 0)
				{
					bWidgetOperand = true;
					TypeSlots.Pop(EAllowShrinking::No);
				}
			}
			else if (C == ')')
			{
				if (!TypeSlots.IsEmpty() && TypeSlots.Last().Depth == ParenDepth) TypeSlots.Pop(EAllowShrinking::No);
				ParenDepth = FMath::Max(0, ParenDepth - 1);
			}
			bTypeOperand = C == TEXT('(') && (Last.Equals(TEXT("sizeof"), ESearchCase::IgnoreCase) ||
				Last.Equals(TEXT("alignof"), ESearchCase::IgnoreCase));
			const bool bPair = I + 1 < End && ((C == TEXT('-') && Text[I+1] == TEXT('>')) ||
				(C == TEXT(':') && Text[I+1] == TEXT(':')));
			Last = Source.Mid(I, bPair ? 2 : 1);
			if (Tokens) Tokens->Emplace(Last);
			I += bPair ? 2 : 1;
			continue;
		}
		const int32 Begin = I++;
		while (I < End && IsIdent(Text[I])) ++I;
		const FStringView Word = Source.Mid(Begin, I-Begin);
		if (Tokens) Tokens->Emplace(Word);
		if (bSubclassArgument)
		{
			// In TSubclassOf<class X> the field needs X's reflected identity.
			// Keep '<' as the preceding token. An ordinary 'class X;' still
			// suppresses suggestions for an intentionally forward-declared type.
			bSubclassArgument = false;
			if (Word.Equals(TEXT("class"), ESearchCase::CaseSensitive)) continue;
		}
		if (Word.Equals(TEXT("class"), ESearchCase::IgnoreCase) || Word.Equals(TEXT("struct"), ESearchCase::IgnoreCase) ||
			Word.Equals(TEXT("enum"), ESearchCase::IgnoreCase) || Word.Equals(TEXT("union"), ESearchCase::IgnoreCase))
		{
			bDeclaration = true;
		}
		else if (bDeclaration)
		{
			if (Word.EndsWith(TEXT("_API"))) continue;
			Result.Declared.Emplace(Word);
			int32 Next = I;
			while (Next < End && FChar::IsWhitespace(Text[Next])) ++Next;
			if (Next < End && (Text[Next] == TEXT('{') || Text[Next] == TEXT(':') || Text[Next] == TEXT('f')))
			{
				Result.Defined.Emplace(Word);
			}
			bDeclaration = false;
		}
		else if (Word.Len() > 1 && FChar::IsUpper(C) && I < End)
		{
			// Wait for a complete type token. Avoid inserting Widget.h
			// halfway through typing UWidgetTree.
			int32 Next = I;
			while (Next < End && FChar::IsWhitespace(Text[Next])) ++Next;
			const bool bPublic = Last.Equals(TEXT("public"), ESearchCase::IgnoreCase);
			const bool bQualifier = Next+1 < End && Text[Next] == TEXT(':') && Text[Next+1] == TEXT(':');
			const bool bWidget = bWidgetOperand && Next < End && (Text[Next] == ')' || Text[Next] == ',');
			const bool bType = bWidget || bQualifier || (bTypeOperand && Next < End && Text[Next] == TEXT(')')) ||
				(Next < End && (IsIdent(Text[Next]) ||
				FCString::Strchr(TEXT("*&<>{("), Text[Next]))) ||
				bPublic || Last == TEXT("<");
			// The editor supplies the base header for the class declaration.
			// Other uses still require a logical import, even in the same file.
			const bool bImplicitBase = bPublic && Word.Equals(ScriptParent, ESearchCase::IgnoreCase);
			if (bType && !bImplicitBase && Last != TEXT(".") && Last != TEXT("::") && Last != TEXT("->")) Result.Types.Emplace(Word);
		}
		bTypeOperand = false;
		bWidgetOperand = false;
		Last = Word;
	}
	return Result;
}
}

bool TokensBeforeCaret(const FString& BeforeCaret, TArray<FString>& Tokens)
{
	Tokens.Reset();
	const FString Marker = TEXT("__UEClingCompletionPoint");
	References(BeforeCaret + TEXT(" ") + Marker, &Tokens);
	return !Tokens.IsEmpty() && Tokens.Pop() == Marker;
}

FIncludeBlock ReadIncludes(const FString& Text)
{
	FIncludeBlock Block;
	int32 At = 0, Generated = INDEX_NONE;
	bool bInComment = false;
	while (At < Text.Len())
	{
		const int32 LF = Text.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, At);
		const int32 Next = LF == INDEX_NONE ? Text.Len() : LF + 1;
		const FString Line = Text.Mid(At, Next - At).TrimStartAndEnd();
		if (!Block.Count && (bInComment || Line.StartsWith(TEXT("/*")) || Line.StartsWith(TEXT("//"))))
		{
			// Permit a copyright preamble, but never move code across a comment.
			if (bInComment || Line.StartsWith(TEXT("/*")))
			{
				const int32 Close = Line.Find(TEXT("*/"));
				if (Close != INDEX_NONE && !Line.Mid(Close + 2).TrimStart().IsEmpty())
				{
					Block.bSafe = false;
					break;
				}
				bInComment = Close == INDEX_NONE;
			}
			if (LF == INDEX_NONE || Line.EndsWith(TEXT("\\"))) Block.bSafe = false;
			Block.Insert = Next;
		}
		else if (Line.StartsWith(TEXT("#include")))
		{
			const FString Target = Line.Mid(8).TrimStart();
			int32 Stop = INDEX_NONE;
			if (Target.StartsWith(TEXT("\""))) Stop = Target.Find(TEXT("\""), ESearchCase::CaseSensitive, ESearchDir::FromStart, 1);
			else if (Target.StartsWith(TEXT("<"))) Stop = Target.Find(TEXT(">"), ESearchCase::CaseSensitive, ESearchDir::FromStart, 1);
			if (Stop <= 1 || Generated != INDEX_NONE || LF == INDEX_NONE ||
				(!Target.Mid(Stop + 1).TrimStart().IsEmpty() && !Target.Mid(Stop + 1).TrimStart().StartsWith(TEXT("//"))))
			{
				Block.bSafe = false;
				break;
			}
			FString Path = Target.Mid(1, Stop-1);
			FPaths::NormalizeFilename(Path);
			Block.Paths.Add(Path);
			++Block.Count;
			if (Path.EndsWith(TEXT(".generated.h"))) Generated = At;
			Block.Insert = Generated == INDEX_NONE ? Next : Generated;
		}
		else if (Line == TEXT("#pragma once") && !Block.Count)
		{
			if (LF == INDEX_NONE) Block.bSafe = false;
			Block.Insert = Next;
		}
		else if (!Line.IsEmpty())
		{
			if (Line.StartsWith(TEXT("#")) || (Line.StartsWith(TEXT("/")) && !Block.Count))
				Block.bSafe = false;
			break;
		}
		At = Next;
		if (LF != INDEX_NONE) ++Block.Lines;
	}
	if (bInComment) Block.bSafe = false;
	Block.End = At;
	if (!Block.Count || !Block.bSafe)
	{
		Block.Lines = Block.End = 0;
	}
	return Block;
}

TArray<FString> FScriptHeaderIndex::Scan(const FString& Directory)
{
	Root = FPaths::ConvertRelativePathToFull(Directory);
	FPaths::NormalizeDirectoryName(Root);
	ByFile.Reset();
	TArray<FString> Paths = FindScriptSourceFiles(Root);
	for (const auto& File : Paths) Refresh(File);
	return Paths;
}

static FScriptHeaderIndex::FHeader DescribeHeader(const FString& Text)
{
	return {References(Text).Defined, Text.StartsWith(UClingScriptStruct::HeaderMarker, ESearchCase::CaseSensitive)};
}

void FScriptHeaderIndex::Refresh(const FString& File)
{
	if (Root.IsEmpty() || (!File.EndsWith(TEXT(".h")) && !File.EndsWith(TEXT(".hpp"))) ||
		File.EndsWith(TEXT(".generated.h"))) return;
	FString Path = FPaths::ConvertRelativePathToFull(File);
	FPaths::NormalizeFilename(Path);
	if (!FPaths::IsUnderDirectory(Path, Root)) return;
	ByFile.Remove(Path);
	FString Text;
	if (FPaths::FileExists(Path) && FFileHelper::LoadFileToString(Text, *Path))
	{
		auto Header = DescribeHeader(Text);
		if (Header.Names.Num()) ByFile.Add(MoveTemp(Path), MoveTemp(Header));
	}
}

static const FPublicTypes& PublicTypes()
{
	static const FPublicTypes Types;
	return Types;
}

FString FindPublicTypeHeader(const FString& Type)
{
	const auto& Public = PublicTypes();
	return Public.Conflicts.Contains(Type) ? FString() : Public.Headers.FindRef(Type);
}

FString FindPublicTypePath(const FString& Type)
{
	if (Type.Len() < 2 || (Type[0] != 'A' && Type[0] != 'U' && Type[0] != 'F')) return {};
	const FString Header = FindPublicTypeHeader(Type);
	const FString* Module = PublicTypes().Owners.Find(Header);
	if (!Module || Module->IsEmpty()) return {};
	return TEXT("/Script/") + *Module + TEXT(".") + Type.Mid(1);
}

void FindPublicTypes(const FString& Prefix, TArray<TPair<FString, FString>>& Names)
{
	if (Prefix.Len() < 3 || !FChar::IsUpper(Prefix[0])) return;
	const auto& Public = PublicTypes();
	for (const auto& Pair : Public.Headers)
	{
		if (Pair.Key.StartsWith(Prefix) && !Public.Conflicts.Contains(Pair.Key)) Names.Emplace(Pair.Key, Pair.Value);
	}
}

static FIncludeEdit FindIncludesImpl(const TArray<FSource>& Files, const FSource* Current, const FString& Before, const FString& Now,
	const FScriptHeaderIndex* Index, const TMultiMap<FString, FString>* Interfaces = nullptr, const FString& ScriptParent = {})
{
	FIncludeEdit Edit;
	if (Before.Equals(Now, ESearchCase::CaseSensitive)) return Edit;
	// An .inl can be included inside a class, function or namespace.
	if (Current && Current->IsInlineFragment()) return Edit;
	const FIncludeBlock Block = ReadIncludes(Now);
	if (!Block.bSafe) return Edit;
	const FReferences After = References(Now, nullptr, ScriptParent, Interfaces != nullptr);
	if (After.Types.IsEmpty()) return Edit;
	const FReferences Old = References(Before, nullptr, ScriptParent, Interfaces != nullptr);
	TSet<FString> Added = After.Types.Difference(Old.Types).Difference(After.Declared);
	if (Added.IsEmpty()) return Edit;
	const auto& Public = PublicTypes();
	TSet<FString> Paths;
	const FString Project = Current ? FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()) : FString();
	const auto Absolute = [&Project](const FString& Path) { return FPaths::ConvertRelativePathToFull(Project, Path); };
	const FString File = Current ? Absolute(Current->RelativePath) : FString();
	const FString Folder = FPaths::GetPath(File) + TEXT("/");
	const FString Scripts = (Project / ClingFileScripts::SourceDirectory()) + TEXT("/");
	const FString Mirror = Scripts + TEXT("Game/");
	TMap<FString, FScriptHeaderIndex::FHeader> Drafts;
	for (const auto& Other : Files)
	{
		if (&Other != Current && (Other.RelativePath.EndsWith(TEXT(".h")) || Other.RelativePath.EndsWith(TEXT(".hpp"))))
		{
			Drafts.Add(Absolute(Other.RelativePath), DescribeHeader(Other.Text));
		}
	}
	for (const FString& Name : Added)
	{
		TSet<FString> Options;
		for (const auto& Macro : ClingSlate::Macros)
			if (Name.Equals(Macro.Name, ESearchCase::CaseSensitive)) Options.Add(Macro.Header);
		if (const FString* Path = Public.Headers.Find(Name)) Options.Add(*Path);
		if (Interfaces)
		{
			for (auto It = Interfaces->CreateConstKeyIterator(Name); It; ++It)
				if (It.Key().Equals(Name, ESearchCase::CaseSensitive)) Options.Add(It.Value());
		}
		const auto Consider = [&](const auto& Pair)
		{
			if (!Pair.Value.Names.Contains(Name) || FPaths::IsSamePath(Pair.Key, File)) return;
			FString Relative = Pair.Key;
			if (!FPaths::MakePathRelativeTo(Relative, *Folder)) return;
			// The include shown on the definition is stable for all callers. Respect existing relative includes.
			if (Pair.Value.bScriptStruct && File.StartsWith(Scripts) && Pair.Key.StartsWith(Mirror) && !Block.Paths.Contains(Relative))
				Relative = Pair.Key.Mid(Scripts.Len());
			Options.Add(Relative);
		};
		for (const auto& Pair : Drafts) Consider(Pair);
		if (Index)
		{
			for (const auto& Pair : Index->ByFile)
				if (!Drafts.Contains(Pair.Key)) Consider(Pair);
		}
		if (Interfaces && !Options.Intersect(Block.Paths).IsEmpty()) continue;
		if (Public.Conflicts.Contains(Name) || Options.Num() > 1)
		{
			Edit.Ambiguous = Name;
			continue;
		}
		if (Options.Num() != 1) continue;
		const FString& Path = *Options.CreateConstIterator();
		if (!Block.Paths.Contains(Path)) Paths.Add(Path);
	}
	TArray<FString> Sorted = Paths.Array();
	Sorted.Sort();
	Edit.Offset = Block.Insert;
	for (int32 I = 0; I < Block.Insert; ++I) if (Now[I] == TEXT('\n')) ++Edit.Line;
	for (const FString& Path : Sorted)
	{
		Edit.Insert += TEXT("#include \"") + Path + TEXT("\"\n");
		++Edit.Count;
	}
	return Edit;
}

FIncludeEdit FindIncludes(const TArray<FSource>& Files, int32 Current, const FString& Before, const FString& Now,
	const FScriptHeaderIndex* Index)
{
	if (!Files.IsValidIndex(Current)) return {};
	return FindIncludesImpl(Files, &Files[Current], Before, Now, Index);
}

FIncludeEdit FindBlueprintIncludes(const TMultiMap<FString, FString>& Interfaces, const FString& Before, const FString& Now,
	const FString& ScriptParent)
{
	return FindIncludesImpl({}, nullptr, Before, Now, nullptr, &Interfaces, ScriptParent);
}

FIncludeEdit FindConsoleIncludes(const FString& Input)
{
	if (Input.StartsWith(TEXT("."))) return {};
	return FindIncludesImpl({}, nullptr, FString(), Input, nullptr);
}
}
