#pragma once

#include "CoreMinimal.h"

// Only tokenize the declaration envelope. In bodies and initializers ignore
// delimiters in comments, character literals, strings and C++ raw strings.
struct FClingScriptDeclarationReader
{
	FClingScriptDeclarationReader(const FString& InSource, FString& InError)
		: Source(InSource), Error(InError) {}

	const FString& Source;
	FString& Error;
	int32 At = 0;

	TCHAR Peek(int32 N = 0) const { return Source.IsValidIndex(At + N) ? Source[At + N] : 0; }

	int32 Line(int32 Pos) const
	{
		int32 N = 1;
		for (int32 I = 0; I < Pos; ++I) N += Source[I] == '\n';
		return N;
	}

	bool Fail(const FString& Reason)
	{
		if (Error.IsEmpty())
			Error = FString::Printf(TEXT("Line %d: %s"), Line(At), *Reason);
		return false;
	}

	// Advance to the next token. Return the insertion point *before* comments
	// on their own lines, keeping a trailing comment with its preceding token.
	int32 Skip()
	{
		int32 LineStart = At == 0 ? 0 : INDEX_NONE;
		bool bLeadingComment = false;
		for (;;)
		{
			if (FChar::IsWhitespace(Peek()))
			{
				if (!bLeadingComment && Peek() == '\n') LineStart = At + 1;
				++At;
				continue;
			}
			if (Peek() != '/') break;
			bLeadingComment = LineStart != INDEX_NONE;
			if (Peek(1) == '/')
			{
				At += 2;
				while (Peek() && Peek() != '\n')
				{
					if (Peek() == '\\' && Peek(1) == '\n') At += 2;
					else if (Peek() == '\\' && Peek(1) == '\r' && Peek(2) == '\n') At += 3;
					else ++At;
				}
			}
			else if (Peek(1) == '*')
			{
				At += 2;
				while (Peek() && !(Peek() == '*' && Peek(1) == '/')) ++At;
				if (!Peek()) { Fail(TEXT("Unclosed block comment.")); break; }
				At += 2;
			}
			else break;
		}
		return LineStart == INDEX_NONE ? At : LineStart;
	}

	FString Identifier()
	{
		Skip();
		const int32 Start = At;
		while (FChar::IsAlnum(Peek()) || Peek() == '_') ++At;
		return Source.Mid(Start, At - Start);
	}

	bool Accept(const TCHAR* Token)
	{
		Skip();
		const int32 Length = FCString::Strlen(Token);
		if (FCString::Strncmp(*Source + At, Token, Length)) return false;
		if (FChar::IsAlnum(Token[Length - 1]) && (FChar::IsAlnum(Peek(Length)) || Peek(Length) == '_')) return false;
		At += Length;
		return true;
	}

	bool Expect(const TCHAR* Token)
	{
		return Accept(Token) || Fail(FString::Printf(TEXT("Expected '%s'."), Token));
	}

	bool Quoted()
	{
		if (Peek() == 'R' && Peek(1) == '"')
		{
			At += 2;
			const int32 Start = At;
			while (Peek() && Peek() != '(' && At - Start <= 16) ++At;
			if (Peek() != '(' || At - Start > 16) return Fail(TEXT("Invalid raw string delimiter."));
			const FString Close = TEXT(")") + Source.Mid(Start, At - Start) + TEXT("\"");
			const int32 End = Source.Find(Close, ESearchCase::CaseSensitive, ESearchDir::FromStart, At + 1);
			if (End == INDEX_NONE) return Fail(TEXT("Unclosed raw string."));
			At = End + Close.Len();
			return true;
		}
		const TCHAR Quote = Peek();
		++At;
		while (Peek() && Peek() != Quote)
		{
			if (Peek() == '\n') return Fail(TEXT("Unclosed string or character literal."));
			if (Peek() == '\\' && Peek(1))
			{
				++At;
				if (Peek() == '\r' && Peek(1) == '\n') ++At;
			}
			++At;
		}
		if (!Peek()) return Fail(TEXT("Unclosed string or character literal."));
		++At;
		return true;
	}

	bool ScanUntil(TCHAR End, int32* ContentEnd = nullptr)
	{
		int32 Depth = 0;
		while (Peek())
		{
			const int32 BeforeTrivia = At;
			Skip();
			const TCHAR C = Peek();
			if (!C) break;
			if (C == End && !Depth)
			{
				if (ContentEnd) *ContentEnd = BeforeTrivia;
				return true;
			}
			if (C == '\'' && At && FChar::IsAlnum(Source[At - 1]) && FChar::IsAlnum(Peek(1)) &&
				Source[At - 1] != 'L' && Source[At - 1] != 'u' && Source[At - 1] != 'U')
			{
				++At; // digit separator
				continue;
			}
			if (C == '"' || C == '\'' || (C == 'R' && Peek(1) == '"'))
			{
				if (!Quoted()) return false;
				continue;
			}
			if (C == '{') ++Depth;
			if (C == '}' && --Depth < 0) return Fail(TEXT("Expected ';' before '}'."));
			++At;
		}
		return Fail(FString::Printf(TEXT("Missing '%c'."), End));
	}
};
