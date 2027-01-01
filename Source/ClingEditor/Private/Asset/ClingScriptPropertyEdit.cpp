#include "Asset/ClingScriptPropertyEdit.h"
#include "Asset/ClingMethodDeclarationReader.h"

namespace ClingPropertyEdit
{
using FSpecs = FClingPropertySpecifiers;
using FSpan = FSpecs::FOptionSpan;
using EGroup = FSpecs::EGroup;

static const FSpecs::FOption* Option(FName Name)
{
	for (const auto& Entry : FSpecs::SupportedOptions())
		if (Name == FName(Entry.Name)) return &Entry;
	return nullptr;
}

static bool Read(const FString& Text, TArray<FSpan>& Items, FString& Error)
{
	FClingMethodDeclarationReader Reader(Text, Error);
	FSpecs Parsed;
	return Reader.Expect(TEXT("UPROPERTY")) && Parsed.Read(Reader, FSpecs::EOwner::ScriptBlueprint, &Items) &&
		(Reader.At == Text.Len() || Reader.Fail(TEXT("Unexpected text after UPROPERTY.")));
}

static FString Quote(const FString& Value)
{
	return TEXT("\"") + Value.Replace(TEXT("\\"), TEXT("\\\\")).Replace(TEXT("\""), TEXT("\\\""))
		.Replace(TEXT("\n"), TEXT("\\n")).Replace(TEXT("\r"), TEXT("\\r")).Replace(TEXT("\t"), TEXT("\\t")) + TEXT("\"");
}

// Delete a token and just one separator. Never split on a comma in a string.
// Keep comments on either side, even when the list becomes empty.
static bool Erase(const FString& Text, const TArray<FSpan>& Items, FSpan Item, FString& Out, FString& Error)
{
	FClingMethodDeclarationReader Reader(Text, Error);
	const FSpan* Parent = Items.FindByPredicate([&](const FSpan& S)
	{
		return !S.bNested && S.Begin < Item.Begin && S.End > Item.End;
	});
	auto Sibling = [&](const FSpan& S)
	{
		return S.bNested == Item.bNested && (!Parent || (S.Begin > Parent->Begin && S.End < Parent->End));
	};
	int32 Prev = INDEX_NONE;
	bool bNext = false;
	for (const FSpan& S : Items)
	{
		if (!Sibling(S)) continue;
		if (S.Begin < Item.Begin) Prev = S.End;
		if (S.Begin > Item.Begin) bNext = true;
	}
	if (Parent && Prev == INDEX_NONE && !bNext)
	{
		// Retain a commented meta=(...) wrapper, otherwise remove it too.
		const FString Surrounding = Text.Mid(Parent->Begin, Item.Begin - Parent->Begin) + Text.Mid(Item.End, Parent->End - Item.End);
		if (!Surrounding.Contains(TEXT("/"))) return Erase(Text, Items, *Parent, Out, Error);
	}
	if (Prev == INDEX_NONE && !bNext)
	{
		Out = Text.Left(Item.Begin) + Text.Mid(Item.End);
		return true;
	}
	Reader.At = Prev == INDEX_NONE ? Item.End : Prev;
	Reader.Skip();
	if (Reader.Peek() != ',') return Reader.Fail(TEXT("Missing property separator."));
	int32 End = Reader.At + 1;
	while (Text.IsValidIndex(End) && (Text[End] == ' ' || Text[End] == '\t')) ++End;
	Out = Prev == INDEX_NONE
		? Text.Left(Item.Begin) + Text.Mid(Item.End, Reader.At - Item.End) + Text.Mid(End)
		: Text.Left(Reader.At) + Text.Mid(End, Item.Begin - End) + Text.Mid(Item.End);
	return true;
}
}

FString FClingScriptPropertyEdit::SelectedOption(const FString& Macro, FClingPropertySpecifiers::EGroup Group)
{
	using namespace ClingPropertyEdit;
	FString Ignored;
	TArray<FSpan> Items;
	if (Read(Macro, Items, Ignored))
		for (const FSpan& S : Items)
			if (!S.bNested)
				if (const auto* Found = Option(S.Key); Found && Found->Group == Group) return Found->Name;
	return {};
}

bool FClingScriptPropertyEdit::Apply(const FString& Macro, FString& Updated, FString& Error) const
{
	using namespace ClingPropertyEdit;
	Error.Reset();
	FClingMethodDeclarationReader Token(Key, Error);
	if (Key.IsEmpty() || Key.Len() >= NAME_SIZE || FChar::IsDigit(Key[0]) ||
		!Token.Identifier().Equals(Key, ESearchCase::CaseSensitive) || FName(*Key).IsNone())
		return Token.Fail(TEXT("Enter one metadata identifier."));
	TArray<FSpan> Items;
	if (!Read(Macro, Items, Error)) return false;
	const FName Name(*Key);
	const bool bSpecifier = Action == EAction::EnableSpecifier || Action == EAction::DisableSpecifier;
	const bool bRemove = Action == EAction::RemoveMetadata || Action == EAction::DisableSpecifier;
	const bool bDedicated = Name == TEXT("Category") || Name == TEXT("DisplayName");
	const auto* Requested = bSpecifier ? Option(Name) : nullptr;
	if (bSpecifier && (!Requested || (Requested->Flags & FSpecs::DelegateFlags)))
		return Token.Fail(TEXT("Unsupported variable specifier."));
	const FSpan* Item = Items.FindByPredicate([&](const FSpan& S)
	{
		if (!bSpecifier) return S.Key == Name && (S.bNested || bDedicated);
		if (S.bNested) return false;
		const auto* Existing = Option(S.Key);
		return S.Key == Name || (!bRemove && Requested->Group != EGroup::None && Existing && Existing->Group == Requested->Group);
	});
	const bool bFlag = Action == EAction::SetFlag;
	const FString Assignment = bFlag || bSpecifier ? FString() : TEXT(" = ") + Quote(Value);
	FString Result;
	if (Item)
	{
		FClingMethodDeclarationReader Reader(Macro, Error);
		Reader.At = Item->Begin;
		Reader.Identifier();
		const int32 KeyEnd = Reader.At;
		if (bRemove || bFlag)
		{
			if (Reader.Accept(TEXT("=")))
			{
				Reader.Skip();
				if (Macro.Mid(KeyEnd, Reader.At - KeyEnd).Contains(TEXT("/")))
					return Reader.Fail(TEXT("Keep the comment inside this entry. Remove it in C++ Source."));
			}
			if (bRemove)
			{
				if (!Erase(Macro, Items, *Item, Result, Error)) return false;
			}
			else Result = Macro.Left(KeyEnd) + Macro.Mid(Item->End);
		}
		else if (bSpecifier) Result = Macro.Left(Item->Begin) + Requested->Name + Macro.Mid(Item->End);
		else if (Reader.Accept(TEXT("=")))
		{
			Reader.Skip();
			Result = Macro.Left(Reader.At) + Quote(Value) + Macro.Mid(Item->End);
		}
		else Result = Macro.Left(KeyEnd) + Assignment + Macro.Mid(Item->End);
	}
	else if (bRemove) Result = Macro;
	else
	{
		const auto* Meta = Items.FindByPredicate([](const FSpan& S) { return !S.bNested && S.Key == TEXT("meta"); });
		const bool bNested = !bDedicated && !bSpecifier;
		const bool bAppendMeta = bNested && Meta;
		int32 At = bAppendMeta ? Meta->End - 1 : Macro.Len() - 1;
		const bool bHasEntries = !bAppendMeta ? !Items.IsEmpty() : Items.ContainsByPredicate([&](const FSpan& S)
		{
			return S.bNested && S.Begin > Meta->Begin && S.End < Meta->End;
		});
		FString Extra = Key + Assignment;
		if (bNested && !Meta) Extra = TEXT("meta = (") + Extra + TEXT(")");
		Result = Macro.Left(At) + (bHasEntries ? TEXT(", ") : TEXT("")) + Extra + Macro.Mid(At);
	}
	Items.Reset();
	if (!Read(Result, Items, Error)) return false;
	Updated = MoveTemp(Result);
	return true;
}
