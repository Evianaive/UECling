// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#include "Asset/ClingScriptDiagnostics.h"

#include "Asset/ClingScriptDocument.h"
#include "Internationalization/Regex.h"
#include "Misc/Paths.h"

namespace ClingScriptDiagnostics
{
static int32 LineStart(const FString& Text, int32 OneBased)
{
	if (OneBased < 1) return INDEX_NONE;
	int32 Start = 0;
	while (--OneBased)
	{
		const int32 End = Text.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Start);
		if (End == INDEX_NONE) return INDEX_NONE;
		Start = End + 1;
	}
	return Start;
}

static void MapToDocument(FItem& Item, const FString& AssetName, const FClingScriptDocument& Doc, const FString& Source,
	bool bLineOnly = false)
{
	if (!Doc.Text.Equals(Source, ESearchCase::CaseSensitive) || Item.Line <= 0) return;
	// Clang reports a byte column in the body fragment, Slate uses TCHAR
	// offsets in the complete line. A brace and body can share that line.
	const FString File = FPaths::GetCleanFilename(Item.File);
	for (const auto& Member : Doc.Members)
	{
		if (!Member.bMethod || File != AssetName + TEXT(".") + Member.Name + TEXT(".cpp")) continue;
		const int32 Start = LineStart(Source, Item.Line);
		if (Start == INDEX_NONE || Item.Line < Member.DeclarationLine) return;
		const bool bBody = Item.Line >= Member.Line;
		if (bBody && Start > Member.End) return; // trailing generated glue
		Item.Method = Member.Name;
		Item.bInScript = true;
		if (!bBody)
		{
			Item.Column = FMath::Max(1, Member.SignatureBegin - Start + 1);
			return;
		}
		const int32 BodyStart = FMath::Max(Start, Member.Begin);
		int32 End = BodyStart;
		while (End < Member.End && Source[End] != '\n' && Source[End] != '\r') ++End;
		if (bLineOnly)
		{
			// Older notebook workers have no column. Only refine the line when
			// the undeclared name is unambiguous within this method's fragment.
			Item.Column = BodyStart - Start + 1;
			const FString Prefix = TEXT("use of undeclared identifier '");
			if (Item.Message.StartsWith(Prefix))
			{
				FString Name, Tail;
				if (!Item.Message.Mid(Prefix.Len()).Split(TEXT("'"), &Name, &Tail) || Name.IsEmpty()) return;
				const FString Fragment = Source.Mid(BodyStart, End - BodyStart);
				const int32 Pos = Fragment.Find(Name, ESearchCase::CaseSensitive);
				if (Pos != INDEX_NONE && Fragment.Find(Name, ESearchCase::CaseSensitive, ESearchDir::FromEnd) == Pos)
					Item.Column += Pos;
			}
			return;
		}
		FTCHARToUTF8 Encoded(*Source + BodyStart, End - BodyStart);
		int32 Bytes = FMath::Clamp(Item.Column - 1, 0, Encoded.Length());
		while (Bytes > 0 && Bytes < Encoded.Length() && (Encoded.Get()[Bytes] & 0xc0) == 0x80) --Bytes;
		Item.Column = BodyStart - Start + FUTF8ToTCHAR(Encoded.Get(), Bytes).Length() + 1;
		return;
	}
}

TArray<FEntry> Parse(const FString& Output, const FString& AssetName, const FClingScriptDocument& Doc,
	const FString& Source, bool bSuccess)
{
	TArray<FEntry> Items;
	if (bSuccess && Output.IsEmpty()) return Items;
	const FRegexPattern Decl(TEXT("^Line ([0-9]+):\\s*(.*)$"));
	const FRegexPattern Legacy(TEXT("^(.+\\.(?:cpp|h|hpp|inl)):([0-9]+):\\s+(.+)$"));
	const FRegexPattern Located(TEXT("^(.+?)(?::([0-9]+)(?::([0-9]+))?|\\(([0-9]+)(?:,\\s*([0-9]+))?\\))\\s*:\\s*(fatal error|error|warning|note)(?: [A-Z]+[0-9]+)?\\s*:\\s*(.+)$"));
	const FRegexPattern Other(TEXT("^(?:(?:clang(?:-cl)?|lld-link|link)(?:\\.exe)?\\s*:\\s*)?(fatal error|error|warning|note)\\s*:\\s*(.+)$"));
	TArray<FString> Lines;
	Output.ParseIntoArrayLines(Lines);
	bool bError = false;
	for (auto& Line : Lines)
	{
		Line.TrimStartAndEndInline();
		FRegexMatcher At(Located, Line);
		FRegexMatcher Compact(Legacy, Line);
		FRegexMatcher Parser(Decl, Line);
		FRegexMatcher Tool(Other, Line);
		auto Item = MakeShared<FItem>();
		if (At.FindNext())
		{
			Item->File = At.GetCaptureGroup(1);
			const int32 Group = At.GetCaptureGroupBeginning(2) >= 0 ? 2 : 4;
			Item->Line = FCString::Atoi(*At.GetCaptureGroup(Group));
			Item->Column = At.GetCaptureGroupBeginning(Group + 1) >= 0 ? FCString::Atoi(*At.GetCaptureGroup(Group + 1)) : 1;
			Item->Severity = At.GetCaptureGroup(6);
			Item->Message = At.GetCaptureGroup(7);
			MapToDocument(*Item, AssetName, Doc, Source);
		}
		else if (Compact.FindNext())
		{
			Item->File = Compact.GetCaptureGroup(1);
			Item->Line = FCString::Atoi(*Compact.GetCaptureGroup(2));
			Item->Column = 1;
			Item->Message = Compact.GetCaptureGroup(3);
			Item->Severity = bSuccess ? TEXT("warning") : TEXT("error");
			MapToDocument(*Item, AssetName, Doc, Source, true);
		}
		else if (Parser.FindNext())
		{
			Item->Severity = TEXT("error");
			Item->Message = Parser.GetCaptureGroup(2);
			Item->Line = FCString::Atoi(*Parser.GetCaptureGroup(1));
			Item->Column = 1;
			Item->bInScript = LineStart(Source, Item->Line) != INDEX_NONE;
		}
		else if (Tool.FindNext())
		{
			Item->Severity = Tool.GetCaptureGroup(1);
			Item->Message = Tool.GetCaptureGroup(2);
		}
		else continue; // source snippets and caret lines remain in the raw output
		bError |= Item->IsError();
		Items.Add(MoveTemp(Item));
	}
	if (!bSuccess && !bError)
	{
		auto Failure = MakeShared<FItem>();
		Failure->Severity = TEXT("error");
		Failure->Message = Output.TrimStartAndEnd();
		if (Failure->Message.IsEmpty()) Failure->Message = TEXT("C++ compilation failed.");
		Items.Insert(Failure, 0);
	}
	return Items;
}
}
