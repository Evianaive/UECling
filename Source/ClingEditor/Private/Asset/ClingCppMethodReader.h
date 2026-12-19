#pragma once

#include "Asset/ClingScriptDeclarationReader.h"
#include "ClingMethodSignature.h"

// Recognize the part of a native signature that can travel through the peer
// call frame. Failure only makes the method local. The full C++ declaration
// and body are always compiled, including function templates and auto results.
struct FClingCppMethodReader : FClingScriptDeclarationReader
{
	using FClingScriptDeclarationReader::FClingScriptDeclarationReader;

	bool Type(FString& Spelling)
	{
		Skip();
		const int32 Begin = At;
		Accept(TEXT("::"));
		do
		{
			const FString Word = Identifier();
			if (Word.IsEmpty() || Word == TEXT("auto") || Word == TEXT("decltype") || Word == TEXT("template") ||
				Word == TEXT("static") || Word == TEXT("constexpr") || Word == TEXT("consteval") || Word == TEXT("const") ||
				Word == TEXT("volatile") || Word == TEXT("inline")) return false;
			if (Accept(TEXT("<")))
			{
				int32 Nested = 1;
				while (Peek() && Nested)
				{
					Skip();
					const TCHAR Ch = Peek();
					if (Ch == '<') ++Nested;
					else if (Ch == '>') --Nested;
					else if (!Ch || !(FChar::IsAlnum(Ch) || Ch == '_' || Ch == ':' || Ch == ',' || Ch == '*')) return false;
					++At;
				}
				if (Nested) return false;
			}
		} while (Accept(TEXT("::")));
		const bool bPointer = Accept(TEXT("*"));
		Spelling = Source.Mid(Begin, At - Begin).TrimStartAndEnd();
		if (bPointer) Spelling = Spelling.LeftChop(1).TrimEnd() + TEXT("*");
		return !Spelling.Contains(TEXT("/*")) && !Spelling.Contains(TEXT("//"));
	}

	bool SkipDefault()
	{
		int32 Depth = 0;
		while (Peek())
		{
			Skip();
			const TCHAR Ch = Peek();
			if (!Ch) break;
			if (!Depth && (Ch == ',' || Ch == ')')) return true;
			if (Ch == '"' || Ch == '\'' || (Ch == 'R' && Peek(1) == '"'))
			{
				if (!Quoted()) return false;
				continue;
			}
			if (Ch == '(' || Ch == '[' || Ch == '{') ++Depth;
			if ((Ch == ')' || Ch == ']' || Ch == '}') && --Depth < 0) return false;
			++At;
		}
		return false;
	}

	bool Read(FClingMethodSignature& Method, const TMap<FString, FString>& Imports)
	{
		// Never transmit a DLL-local class view itself. A direct script pointer
		// parameter can be lowered to its UObject and rebound in the recipient.
		const auto ContainsView = [&](const FString& Value)
		{
			for (const auto& Import : Imports)
				if (Value.Contains(Import.Key.LeftChop(1), ESearchCase::CaseSensitive)) return true;
			return false;
		};
		FString Result;
		TArray<FClingMethodParameter> Params;
		if (!Type(Result) || ContainsView(Result) || Identifier() != Method.Name || !Accept(TEXT("("))) return false;
		if (!Accept(TEXT(")")))
		{
			do
			{
				FClingMethodParameter P;
				const bool bConst = Accept(TEXT("const"));
				if (!Type(P.Type)) return false;
				const bool bRef = Accept(TEXT("&"));
				if (bConst && !bRef) return false;
				if (bRef) P.Mode = bConst ? EClingParameterMode::ConstReference : EClingParameterMode::InOut;
				if (const auto* Path = Imports.Find(P.Type))
				{
					if (bRef) return false;
					P.ScriptPath = *Path;
				}
				else if (ContainsView(P.Type)) return false;
				P.Name = Identifier();
				if (P.Name.IsEmpty() || P.Name.StartsWith(TEXT("Cling"))) return false;
				if (Accept(TEXT("=")) && !SkipDefault()) return false;
				Params.Add(MoveTemp(P));
			} while (Accept(TEXT(",")));
			if (!Accept(TEXT(")"))) return false;
		}
		Accept(TEXT("const"));
		Accept(TEXT("noexcept"));
		Skip();
		if (Peek() || !Error.IsEmpty()) return false;
		Method.Type = MoveTemp(Result);
		Method.Parameters = MoveTemp(Params);
		return true;
	}
};
