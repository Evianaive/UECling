#include "ClingConsoleLanguage.h"

#include "Asset/ClingScriptIncludes.h"
#include "ClingConsoleAssist.h"
#include "Misc/Paths.h"

bool FClingConsoleLanguage::Prepare(const FString& Input)
{
	*this = {};
	if (Input.IsEmpty() || Input.Len() > 8192 || Input.TrimStart().StartsWith(TEXT("."))) return false;
	TArray<FString> Tokens;
	if (!ClingTypedScriptAssets::TokensBeforeCaret(Input, Tokens) || Tokens.IsEmpty()) return false;
	int32 Depth = 0;
	for (int32 I = Tokens.Num()-1; I >= 0; --I)
	{
		const auto& Token = Tokens[I];
		if (Token == TEXT(")")) ++Depth;
		else if (Token == TEXT("("))
		{
			if (Depth == 0) { bSignature = true; break; }
			--Depth;
		}
		else if (Token == TEXT(";") && !Depth) break;
	}
	while (Prefix < Input.Len())
	{
		TCHAR C = Input[Input.Len()-1-Prefix];
		if (!FChar::IsAlnum(C) && C != '_') break;
		++Prefix;
	}
	bComplete = (Prefix && !FChar::IsDigit(Input[Input.Len()-Prefix])) ||
		Input.EndsWith(TEXT("::")) || Input.EndsWith(TEXT(".")) || Input.EndsWith(TEXT("->"));
	if (!bComplete && !bSignature) return false;
	Buffer = Input;
	return true;
}

void FClingConsoleLanguage::Request(ICppLanguageSession& Session, const FString& Workspace)
{
	const auto Headers = ClingTypedScriptAssets::ReadIncludes(Buffer);
	// Include directives must remain at file scope. Wrap expressions in an
	// unsaved function body so completion works after '.', '->' and '('.
	FString Text = ClingConsoleAssist::Context() + Buffer.Left(Headers.End) +
		TEXT("void __UEClingConsoleInput() {\n") + Buffer.Mid(Headers.End);
	Line = Column = 0;
	for (TCHAR C : Text)
	{
		if (C == '\n') { ++Line; Column = 0; }
		else ++Column;
	}
	Text += TEXT(";\n}\n");
	Session.Request(Workspace / TEXT("UEClingConsole.cpp"), Text, Line, Column, bComplete, bSignature);
	Version = Session.ResultVersion();
	bSent = true;
	bReceived = false;
}

bool FClingConsoleLanguage::Poll(const ICppLanguageSession& Session)
{
	if (!bSent || Version == Session.ResultVersion()) return false;
	Version = Session.ResultVersion();
	bReceived = true;
	return true;
}

double FClingConsoleLanguage::NextIndexRetryDelay()
{
	if (EmptyReplies >= 5) return 0;
	const double Delay = 0.5 * (1 << EmptyReplies);
	++EmptyReplies;
	return Delay;
}

void FClingConsoleLanguage::Suggest(const ICppLanguageSession* Session, TArray<FConsoleSuggestion>& Out, bool bAutoInclude)
{
	CurrentSignature = {};
	const int32 First = Out.Num();
	if (bReceived && Session && Session->IsReady() && Version == Session->ResultVersion())
	{
		const auto& Hint = Session->Signature();
		if (bSignature) CurrentSignature.Set(Hint.Label, Hint.Start, Hint.End);
		FString Help = CurrentSignature.Help();
		TSet<FString> Seen;
		if (bComplete) for (const auto& Item : Session->Completions())
		{
			const FString& Insert = Item.InsertText.IsEmpty() ? Item.Label : Item.InsertText;
			if (Insert.IsEmpty() || Insert.Contains(TEXT("\n")) || Insert.Contains(TEXT("\r"))) continue;
			int32 Replace = Prefix;
			if (Item.Replacement)
			{
				const auto& Range = *Item.Replacement;
				if (Range.Line != Line || Range.EndLine != Line || Range.EndCharacter != Column ||
					Range.Character < Column-Prefix || Range.Character > Column) continue;
				Replace = Column - Range.Character;
			}
			FString Command = Buffer.LeftChop(Replace) + Insert;
			if (Insert.EndsWith(TEXT("()")) && Item.Parameters.StartsWith(TEXT("(")) &&
				!Item.Parameters.StartsWith(TEXT("()")) && !Item.Parameters.StartsWith(TEXT("(void)")))
				Command.LeftChopInline(1);
			FString Info = Item.Label + Item.Parameters;
			if (!Item.Description.IsEmpty()) Info = Item.Description + TEXT(" ") + Info;
			else if (!Item.Detail.IsEmpty()) Info += TEXT("\n") + Item.Detail;
			for (const auto& Edit : Item.AdditionalEdits)
			{
				if (Edit.Line != Edit.EndLine || Edit.Character != Edit.EndCharacter ||
					Edit.Character != 0 || Edit.Line < 0 || Edit.Line > Line) continue;
				if (bAutoInclude) ClingConsoleAssist::InsertHeader(Command, Edit.Text);
				const FString Directive = Edit.Text.TrimStartAndEnd();
				if (Directive.StartsWith(TEXT("#include")) && !Info.Contains(Directive)) Info += TEXT("\n") + Directive;
			}
			if (Command.Equals(Buffer, ESearchCase::CaseSensitive) || Seen.Contains(Command)) continue;
			Seen.Add(Command);
			if (!Help.IsEmpty()) Info += TEXT("\n") + Help;
			Out.Emplace(MoveTemp(Command), MoveTemp(Info));
			if (Out.Num() - First >= 40) break;
		}
		if (Out.Num() == First && !Help.IsEmpty()) Out.Emplace(Buffer, MoveTemp(Help));
	}
	if (First == Out.Num()) ClingConsoleAssist::Suggest(Buffer, Out, bAutoInclude, CurrentSignature);
}
