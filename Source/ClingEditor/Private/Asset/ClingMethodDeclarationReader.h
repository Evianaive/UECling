#pragma once

#include "Asset/ClingScriptDeclarationReader.h"
#include "Asset/ClingFunctionMetadata.h"
#include "Asset/ClingCppMethodReader.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "EdGraph/EdGraphPin.h"

/** Read reflected declarations. Native signatures and all bodies are checked by the external compiler. */
struct FClingMethodDeclarationReader : FClingScriptDeclarationReader
{
	using FClingScriptDeclarationReader::FClingScriptDeclarationReader;

	TMap<FString, FString> Imports;
	// A script's own class and bases are visible without importing themselves.
	TMap<FString, FString> VisibleClasses;
	// A Script Struct can refer to a reflected type in the same UHT batch,
	// before that type has a registered object from which to make a K2 pin.
	TFunction<bool(const FString&, FString&)> TypeResolver;
	bool ReadValue(FString& Out)
	{
		Skip();
		if (Peek() != '"')
		{
			const int32 Start = At;
			while (FChar::IsAlnum(Peek()) || Peek() == '_' || Peek() == '.' || Peek() == '+' || Peek() == '-') ++At;
			Out = Source.Mid(Start, At - Start);
			return !Out.IsEmpty() || Fail(TEXT("Expected a metadata value. Quote text with spaces or punctuation."));
		}
		++At;
		while (Peek() && Peek() != '"')
		{
			TCHAR C = Peek();
			if (C == '\n' || C == '\r') return Fail(TEXT("Unclosed metadata string."));
			++At;
			if (C == '\\')
			{
				switch (Peek())
				{
				case 'n': C = '\n'; break;
				case 'r': C = '\r'; break;
				case 't': C = '\t'; break;
				case '\\': case '"': C = Peek(); break;
				default: return Fail(TEXT("Unknown escape in metadata value."));
				}
				++At;
			}
			Out.AppendChar(C);
		}
		return Expect(TEXT("\""));
	}

	bool ReadMetadata(TArray<FClingFunctionMeta>& Items)
	{
		if (!Expect(TEXT("=")) || !Expect(TEXT("("))) return false;
		if (Accept(TEXT(")"))) return true;
		do
		{
			FClingFunctionMeta Item;
			Item.Key = Identifier();
			if (Item.Key.IsEmpty()) return Fail(TEXT("Expected a metadata key."));
			Item.bFlag = !Accept(TEXT("="));
			if (!Item.bFlag && !ReadValue(Item.Value)) return false;
			Items.Add(MoveTemp(Item));
		} while (Accept(TEXT(",")));
		return Expect(TEXT(")"));
	}

	bool ReadSpecifiers(FClingMethodSignature& Method)
	{
		if (!Expect(TEXT("("))) return false;
		TSet<FString> Seen;
		do
		{
			const FString Key = Identifier();
			if (Key.IsEmpty() || Seen.Contains(Key)) return Fail(TEXT("Missing or duplicate UFUNCTION specifier: ") + Key);
			Seen.Add(Key);
			if (Key == TEXT("BlueprintCallable")) continue;
			if (Key == TEXT("BlueprintPure"))
			{
				Method.bPure = true;
				if (Accept(TEXT("=")))
				{
					if (Accept(TEXT("false"))) Method.bPure = false;
					else if (!Expect(TEXT("true"))) return false;
				}
			}
			else if (Key == TEXT("Category"))
			{
				if (!Expect(TEXT("=")) || !ReadValue(Method.Category)) return false;
				if (Method.Category.TrimStartAndEnd().IsEmpty() || Method.Category.Contains(TEXT("\n")) ||
					Method.Category.Contains(TEXT("\r"))) return Fail(TEXT("Expected a nonempty, single-line category."));
			}
			else if (Key == TEXT("CallInEditor")) Method.bCallInEditor = true;
			else if (Key == TEXT("Exec")) Method.bExec = true;
			else if (Key == TEXT("BlueprintAuthorityOnly")) Method.bAuthorityOnly = true;
			else if (Key == TEXT("BlueprintCosmetic")) Method.bCosmetic = true;
			else if (Key == TEXT("meta"))
			{
				if (!ReadMetadata(Method.Metadata)) return false;
			}
			else return Fail(TEXT("Unsupported UFUNCTION specifier: ") + Key);
		} while (Accept(TEXT(",")));
		return (Seen.Contains(TEXT("BlueprintCallable")) || Method.bPure || Fail(TEXT("Declare BlueprintCallable or BlueprintPure."))) && Expect(TEXT(")"));
	}

	bool TypeSpelling(FString& Type, int32 Depth = 0)
	{
		Type = Identifier();
		if (Type.IsEmpty()) return Fail(TEXT("Missing C++ type."));
		if (Accept(TEXT("<")))
		{
			if (Depth >= 2) return Fail(TEXT("Nested containers are not supported by Blueprint pins."));
			FString Inner;
			// The elaborated form TSubclassOf<class AActor> names the same
			// constraint as TSubclassOf<AActor>. Keep the source spelling intact.
			if (Type == TEXT("TSubclassOf")) Accept(TEXT("class"));
			if (!TypeSpelling(Inner, Depth + 1)) return false;
			Type += TEXT("<") + Inner;
			if (Accept(TEXT(",")))
			{
				if (!TypeSpelling(Inner, Depth + 1)) return false;
				Type += TEXT(", ") + Inner;
			}
			if (!Expect(TEXT(">"))) return false;
			Type += TEXT(">");
		}
		if (Accept(TEXT("*"))) Type += TEXT("*");
		return true;
	}

	bool ReadType(FString& Type, bool bReturn, FClingMethodParameter* Param = nullptr, FClingMethodSignature* Method = nullptr)
	{
		if (!TypeSpelling(Type)) return false;
		if (auto* Path = Imports.Find(Type))
		{
			if (bReturn || !Param) return Fail(TEXT("Script Blueprint views are borrowed inputs. Return a native UObject* instead."));
			Param->ScriptPath = *Path;
			return true;
		}
		if (Type == TEXT("void")) return bReturn || Fail(TEXT("Only a function result can be void. Use () for no arguments."));
		FString Reason;
		if (TypeResolver) return TypeResolver(Type, Reason) || Fail(Reason);
		FEdGraphPinType Pin;
		return ClingScriptMethodEditor::MakeMethodPin(Type, Pin, Reason, Method ? &VisibleClasses : nullptr,
			Method ? &Method->ScriptClassPaths : nullptr) || Fail(Reason);
	}

	bool ReadDefault(FClingMethodParameter& Param)
	{
		Skip();
		int32 Start = At;
		int32 Depth = 0;
		while (Peek())
		{
			const TCHAR C = Peek();
			if ((C == ',' || C == ')') && Depth == 0) break;
			if (C == '"')
			{
				if (!Quoted()) return false;
				continue;
			}
			if (C == '(') ++Depth;
			if (C == ')') --Depth;
			++At;
		}
		Param.Default = Source.Mid(Start, At - Start).TrimStartAndEnd();
		return ClingScriptMethodEditor::SetMethodDefault(Param) ||
			Fail(TEXT("Unsupported or out-of-range default for ") + Param.Name + TEXT(". Use a matching input literal."));
	}

	bool ReadParameterSpecifiers(FClingMethodParameter& Param, bool& bInOut)
	{
		if (!Accept(TEXT("UPARAM"))) return true;
		if (!Expect(TEXT("("))) return false;
		TSet<FString> Seen;
		do
		{
			const FString Key = Identifier();
			if (Key.IsEmpty() || Seen.Contains(Key)) return Fail(TEXT("Missing or duplicate UPARAM specifier: ") + Key);
			Seen.Add(Key);
			if (Key == TEXT("ref")) bInOut = true;
			else if (Key == TEXT("DisplayName"))
			{
				FClingFunctionMeta Item;
				Item.Key = Key;
				if (!Expect(TEXT("=")) || !ReadValue(Item.Value)) return false;
				Param.Metadata.Add(MoveTemp(Item));
			}
			else if (Key == TEXT("meta"))
			{
				if (!ReadMetadata(Param.Metadata)) return false;
			}
			else return Fail(TEXT("Unsupported UPARAM specifier: ") + Key);
		} while (Accept(TEXT(",")));
		return Expect(TEXT(")"));
	}

	bool ReadParameters(FClingMethodSignature& Method)
	{
		if (!Expect(TEXT("("))) return false;
		if (Accept(TEXT(")"))) return true;
		TSet<FName> Names;
		bool bNeedDefault = false;
		do
		{
			FClingMethodParameter Param;
			bool bInOut = false;
			if (!ReadParameterSpecifiers(Param, bInOut)) return false;
			const bool bConst = Accept(TEXT("const"));
			if (!ReadType(Param.Type, false, &Param, &Method)) return false;
			const bool bRef = Accept(TEXT("&"));
			if (!Param.ScriptPath.IsEmpty() && (bRef || bConst || bInOut)) return Fail(TEXT("Pass Script Blueprint objects as pointers by value."));
			if (bInOut && (!bRef || bConst)) return Fail(TEXT("UPARAM(ref) requires a mutable T& input."));
			if (bConst && (!bRef || Param.Type.EndsWith(TEXT("*")))) return Fail(TEXT("Use const T& for a read-only input, or UObject* by value."));
			if (bRef)
			{
				Param.Mode = bConst ? EClingParameterMode::ConstReference :
					bInOut ? EClingParameterMode::InOut : EClingParameterMode::Output;
			}
			Param.Name = Identifier();
			if (!ClingScriptMethodEditor::IsParameterName(Param.Name))
				return Fail(TEXT("Missing or reserved Blueprint parameter name: ") + Param.Name);
			const FName Key(*Param.Name);
			if (Names.Contains(Key)) return Fail(TEXT("Duplicate parameter: ") + Param.Name);
			Names.Add(Key);
			if (Accept(TEXT("=")))
			{
				if (!ReadDefault(Param)) return false;
				bNeedDefault = true;
			}
			else if (bNeedDefault) return Fail(TEXT("Parameters after a default argument also require a default."));
			Method.Parameters.Add(MoveTemp(Param));
		} while (Accept(TEXT(",")));
		return Expect(TEXT(")"));
	}

	// A helper's full declaration belongs to Clang. Only find the name, the
	// top-level parameter list and the method body. In particular, never treat
	// a non-reflected field, forward declaration or global as a helper.
	bool ReadCppSignature(FClingScriptDocument::FMember& Member, const UClass* Parent = nullptr)
	{
		Member.bMethod = true;
		Member.SignatureBegin = At;
		int32 NameAt = INDEX_NONE, Parens = 0, Brackets = 0, Angles = 0;
		FString Previous;
		bool bParameters = false;
		while (Peek())
		{
			const int32 End = At;
			Skip();
			const TCHAR C = Peek();
			if (!C || (!Parens && (C == ';' || C == '}' || C == '#'))) break;
			if (!Parens && !Brackets && C == '{')
			{
				if (!bParameters) break;
				Member.SignatureEnd = End;
				Member.CppSignature = Source.Mid(Member.SignatureBegin, End - Member.SignatureBegin);
				Member.Type = Source.Mid(Member.SignatureBegin, NameAt - Member.SignatureBegin).TrimStartAndEnd();
				if (Member.Type.IsEmpty()) return Fail(TEXT("A C++ method needs a return type."));
				FString Ignored;
				FClingCppMethodReader Candidate(Member.CppSignature, Ignored);
				Member.bCppPeer = Candidate.Read(Member, Imports);
				if (Member.bCppVirtual && !Member.bCppPeer)
					return Fail(TEXT("Unsupported virtual signature for ") + Member.Name +
						TEXT(". Use a value or void return and named parameters (values, pointers, const or mutable references)."));
				return true;
			}
			if (C == '"' || C == '\'' || (C == 'R' && Peek(1) == '"'))
			{
				if (!Quoted()) return false;
				continue;
			}
			if (FChar::IsAlpha(C) || C == '_')
			{
				const int32 Start = At;
				const FString Token = Identifier();
				if (Parens || Brackets || Angles) continue;
				if (!bParameters)
				{
					if (Token == TEXT("virtual") && Parent) Member.bCppVirtual = true;
					else if (Token == TEXT("virtual") || Token == TEXT("friend") || Token == TEXT("operator") ||
						Token == TEXT("UPROPERTY") || Token == TEXT("UFUNCTION") || Token == TEXT("UCLASS"))
						return Fail(TEXT("Use a regular C++ member function with a body."));
					if (Token == TEXT("static")) Member.bConst = true;
					Previous = Token;
					NameAt = Start;
				}
				else if (Token == TEXT("override"))
				{
					// Only a known K2 slot uses the reflected parameter grammar.
					// Clang checks native override against the real superclass.
					if (!Parent || (!Member.bCppVirtual && FClingScriptDocument::CanOverride(Parent, FName(*Member.Name))))
					{
						At = Member.SignatureBegin;
						return ReadSignature(Member, true);
					}
					Member.bCppVirtual = true;
				}
				else if (Token == TEXT("final") && Parent) Member.bCppVirtual = true;
				else if (Token == TEXT("const")) Member.bConst = true;
				continue;
			}
			if (C == '(')
			{
				if (!Parens && !Brackets && !Angles && !bParameters && Previous != TEXT("decltype") &&
					Previous != TEXT("alignas") && Previous != TEXT("noexcept"))
				{
					if (Previous.IsEmpty() || NameAt <= Member.SignatureBegin) break;
					Member.Name = Previous;
					bParameters = true;
				}
				++Parens;
			}
			else if (C == ')' && --Parens < 0) break;
			else if (C == '[') ++Brackets;
			else if (C == ']' && --Brackets < 0) break;
			else if (!Parens && !Brackets && !bParameters)
			{
				if (C == '<') ++Angles;
				if (C == '>' && Angles) --Angles;
				if (!Angles && (C == '=' || C == ',' || (C == ':' && Peek(1) != ':' && Peek(-1) != ':'))) break;
			}
			++At;
		}
		return Fail(TEXT("Expected UPROPERTY for data, UFUNCTION for a Blueprint call, or a C++ method with a body."));
	}

	bool ReadSignature(FClingScriptDocument::FMember& Member, bool bBare = false)
	{
		Member.bMethod = true;
		if (!bBare)
		{
			if (!ReadSpecifiers(Member)) return false;
			Member.SpecifiersEnd = At;
		}
		Skip();
		Member.SignatureBegin = At;
		if (!ReadType(Member.Type, true, nullptr, &Member)) return false;
		Member.Name = Identifier();
		if (!ReadParameters(Member)) return false;
		const int32 Close = At;
		Member.bConst = Accept(TEXT("const"));
		Member.SignatureEnd = Member.bConst ? At : Close;
		Member.bOverride = Accept(TEXT("override"));
		if (Member.bOverride) Member.SignatureEnd = At;
		else if (bBare) return Fail(TEXT("Expected override after the parameter list."));
		if (Member.bPure)
		{
			if (!Member.HasReturn() && !Member.Parameters.ContainsByPredicate([](const auto& P){ return P.IsOutput(); }))
				return Fail(TEXT("A BlueprintPure function needs a return value or an output."));
			if (Member.Parameters.ContainsByPredicate([](const auto& P){ return P.Mode == EClingParameterMode::InOut; }))
				return Fail(TEXT("A BlueprintPure function cannot modify an input."));
		}
		// NumParms is an 8-bit field of UFunction. Reject invalid declarations before K2 sees them.
		if (Member.Parameters.Num() + (Member.HasReturn() ? 1 : 0) > MAX_uint8)
			return Fail(TEXT("This signature exceeds UFunction::NumParms."));
		FString Reason;
		return ClingFunctionMetadata::Validate(Member, Reason) || Fail(Reason);
	}
};
