#include "ClingConsoleAssist.h"

#include "Asset/ClingScriptCatalog.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "UObject/UObjectGlobals.h"

namespace ClingConsoleAssist
{
namespace
{
// Completion only. The interpreter owns session state. Don't replay commands or
// infer a declaration from the Output Log's persistent command history.
FClingScriptDocument Scope;
FClingScriptCatalog Catalog;
FString Declarations;
FString Preamble;
TArray<int32> CellSizes;

bool IsType(const FString& Name)
{
	static const TSet<FString> Basic = {TEXT("bool"), TEXT("int"), TEXT("int32"), TEXT("int64"),
		TEXT("uint32"), TEXT("uint64"), TEXT("float"), TEXT("double"), TEXT("void"), TEXT("FString"),
		TEXT("FText"), TEXT("FName"), TEXT("FVector"), TEXT("FRotator")};
	return Basic.Contains(Name) || Catalog.HasType(Name) || !ClingTypedScriptAssets::FindPublicTypeHeader(Name).IsEmpty();
}

// Keep simple file-scope declarations only. In particular a parameter or a
// name inside a brace block must not become a receiver in the next command.
void ReadDeclaration(const TArray<FString>& Tokens, int32 First, int32 End)
{
	int32 I = First;
	while (I < End && (Tokens[I] == TEXT("static") || Tokens[I] == TEXT("const") ||
		Tokens[I] == TEXT("inline") || Tokens[I] == TEXT("constexpr"))) ++I;
	if (I + 1 >= End || !IsType(Tokens[I])) return;
	FClingScriptDocument::FMember Member;
	Member.Type = Tokens[I++];
	if (Tokens[I] == TEXT("*") || Tokens[I] == TEXT("&")) Member.Type += Tokens[I++];
	if (I >= End || !ClingScriptMethodEditor::IsMemberName(Tokens[I])) return;
	Member.Name = Tokens[I++];
	if (I < End && Tokens[I] == TEXT("("))
	{
		if (Tokens[End-1] != TEXT(")") || Tokens[End] != TEXT("{")) return;
		Member.bMethod = true;
		Member.CppSignature = Member.Type + TEXT(" ") + Member.Name + TEXT("(");
		for (++I; I < End-1; ++I)
		{
			if (Tokens[I] == TEXT("=")) return; // don't retain default expressions
			if (Tokens[I] == TEXT(",")) Member.CppSignature += TEXT(", ");
			else
			{
				if (Tokens[I-1] != TEXT("(") && Tokens[I-1] != TEXT(",") && Tokens[I] != TEXT("*") &&
					Tokens[I] != TEXT("&")) Member.CppSignature += TEXT(" ");
				Member.CppSignature += Tokens[I];
			}
		}
		Member.CppSignature += TEXT(")");
	}
	else if (I < End && Tokens[I] != TEXT("=")) return;
	if (Member.Type.Len() + Member.Name.Len() + Member.CppSignature.Len() > 512) return;
	Scope.Members.RemoveAll([&](const auto& Old) { return Old.Name == Member.Name; });
	if (Scope.Members.Num() >= 96) Scope.Members.RemoveAt(0, 1, EAllowShrinking::No);
	Scope.Members.Add(MoveTemp(Member));
}
}

void Commit(const FString& Source)
{
	check(IsInGameThread());
	if (Source.IsEmpty())
	{
		Scope.Members.Reset();
		Declarations.Reset();
		Preamble.Reset();
		CellSizes.Reset();
		Catalog.InvalidateAssets();
		return;
	}
	if (Source.Len() > 32768) return;
	// Unsaved parser input only. Keep complete cells, including auto initializers
	// and headers, so the remote parser can resolve receivers across commands.
	while (CellSizes.Num() >= 96 || Preamble.Len() + Source.Len() + 1 > 65536)
	{
		Preamble.RightChopInline(CellSizes[0]);
		CellSizes.RemoveAt(0);
	}
	CellSizes.Add(Source.Len() + 1);
	Preamble += Source + TEXT("\n");
	TArray<FString> Words;
	if (!ClingTypedScriptAssets::TokensBeforeCaret(Source + TEXT("\n"), Words)) return;
	if (!IsGarbageCollecting() && !UE::IsSavingPackage()) Catalog.RefreshConsole();
	int32 Start = 0, Depth = 0;
	for (int32 I = 0; I < Words.Num(); ++I)
	{
		if (!Depth && (Words[I] == TEXT(";") || Words[I] == TEXT("{")))
		{
			ReadDeclaration(Words, Start, I);
			Start = I + 1;
		}
		if (Words[I] == TEXT("{")) ++Depth;
		else if (Words[I] == TEXT("}") && Depth && !--Depth) Start = I + 1;
	}
	Declarations.Reset();
	for (const auto& Member : Scope.Members)
		if (!Member.bMethod) Declarations += Member.Type + TEXT(" ") + Member.Name + TEXT(";\n");
}

const FString& Context()
{
	return Preamble;
}

void InsertHeader(FString& Command, const FString& Directive)
{
	// Rebase only a literal header insertion. Never apply arbitrary server
	// edits against the hidden session prefix or other parts of the command.
	const FString Line = Directive.TrimStartAndEnd();
	if (!Line.StartsWith(TEXT("#include"), ESearchCase::CaseSensitive)) return;
	const FString Target = Line.Mid(8).TrimStart();
	if (Target.Len() < 3 || !((Target[0] == '"' && Target.EndsWith(TEXT("\""))) ||
		(Target[0] == '<' && Target.EndsWith(TEXT(">"))))) return;
	FString Path = Target.Mid(1, Target.Len()-2);
	Path.ReplaceInline(TEXT("\\"), TEXT("/"));
	if (Path.StartsWith(TEXT("/")) || Path.Contains(TEXT("..")) || Path.EndsWith(TEXT(".generated.h"))) return;
	for (const TCHAR C : Path)
		if (!FChar::IsAlnum(C) && C != '_' && C != '-' && C != '.' && C != '/' && C != '+' && C != ' ') return;
	const auto Block = ClingTypedScriptAssets::ReadIncludes(Command);
	if (Block.bSafe && !Block.Paths.Contains(Path))
		Command.InsertAt(Block.Insert, TEXT("#include ") + Target + TEXT("\n"));
}

void FSignature::Set(const FString& InLabel, int32 Start, int32 End)
{
	Label = InLabel;
	Active = Start >= 0 && End > Start && End <= Label.Len() ? Label.Mid(Start, End-Start) : FString();
}

FString FSignature::Help() const
{
	return Active.IsEmpty() ? Label : Label + TEXT("\nParameter: ") + Active;
}

void Suggest(const FString& Input, TArray<FConsoleSuggestion>& Out, bool bAutoInclude, FSignature& Signature)
{
	if (!IsInGameThread() || IsGarbageCollecting() || UE::IsSavingPackage() ||
		Input.IsEmpty() || Input.Len() > 8192 || Input.TrimStart().StartsWith(TEXT("."))) return;
	// The stock Output Log provides a whole buffer, not a cursor offset.
	// Return a replacement for the whole buffer and put explanations in Help.
	Catalog.RefreshConsole();
	constexpr int32 MaxRows = 40;
	auto Candidates = Catalog.Suggest(Declarations + Input, Input, Scope, false, FString());
	// A reflected class can have hundreds of members. Reserve space for the
	// common C++ methods before the Output Log sorts its bounded list by name.
	// Leave typed prefixes and argument hints in the catalog's original order.
	if (Candidates.Num() > MaxRows &&
		(Input.EndsWith(TEXT("->")) || Input.EndsWith(TEXT(".")) || Input.EndsWith(TEXT("::"))))
	{
		Candidates.StableSort([](const auto& A, const auto& B)
		{
			return A->Symbol.Kind == FClingScriptSymbol::EKind::Method &&
				B->Symbol.Kind != FClingScriptSymbol::EKind::Method;
		});
	}
	TSet<FString> Seen;
	for (const auto& Candidate : Candidates)
	{
		const auto& Item = *Candidate;
		if (Item.Symbol.bStatic && !Item.bInsideCall && Item.Insert.Contains(TEXT("::"))) continue;
		FString Replacement = Input;
		FString Help = Item.Symbol.Declaration;
		if (Item.bInsideCall)
		{
			Signature.Set(Item.Symbol.Declaration, Item.ArgStart, Item.ArgEnd);
			Help = Signature.Help();
		}
		else
		{
			if (Item.Insert.IsEmpty() || (!Item.Replace.IsEmpty() && !Input.EndsWith(Item.Replace, ESearchCase::CaseSensitive))) continue;
			Replacement.LeftChopInline(Item.Replace.Len());
			Replacement += Item.Insert;
			if (Item.Symbol.bArguments && Item.Insert.EndsWith(TEXT("()"))) Replacement.LeftChopInline(1);
			if (Replacement.Equals(Input, ESearchCase::CaseSensitive)) continue;
			if (bAutoInclude && !Item.Symbol.Header.IsEmpty() && (Item.Symbol.bStatic ||
				Item.Symbol.Kind == FClingScriptSymbol::EKind::Type || Input.Contains(Item.Symbol.Owner, ESearchCase::CaseSensitive)))
				InsertHeader(Replacement, TEXT("#include \"") + Item.Symbol.Header + TEXT("\""));
		}
		if (Seen.Contains(Replacement)) continue;
		Seen.Add(Replacement);
		if (!Item.Symbol.Header.IsEmpty()) Help += TEXT("\n") + Item.Symbol.Header;
		Out.Emplace(MoveTemp(Replacement), MoveTemp(Help));
		if (Out.Num() >= MaxRows) break;
	}
}
}
