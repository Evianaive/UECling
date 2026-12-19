#pragma once

#include "Asset/ClingScriptDeclarationReader.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "EdGraph/EdGraphPin.h"

/** Only parse the reflected interface. C++ bodies and overload resolution
 *  belong to the external compiler. */
struct FClingMethodDeclarationReader : FClingScriptDeclarationReader
{
	using FClingScriptDeclarationReader::FClingScriptDeclarationReader;

	TMap<FString, FString> Imports;
	bool ReadSpecifiers(FClingMethodSignature& Method)
	{
		if (!Expect(TEXT("("))) return false;
		bool bCallable = false;
		for (;;)
		{
			if (!bCallable && Accept(TEXT("BlueprintCallable"))) bCallable = true;
			else if (!Method.bPure && Accept(TEXT("BlueprintPure"))) Method.bPure = true;
			else if (Method.Category.IsEmpty() && Accept(TEXT("Category")))
			{
				if (!Expect(TEXT("=")) || !Expect(TEXT("\""))) return false;
				const int32 Start = At;
				while (Peek() && Peek() != '"' && Peek() != '\n' && Peek() != '\\') ++At;
				Method.Category = Source.Mid(Start, At - Start);
				if (Method.Category.TrimStartAndEnd().IsEmpty() || Peek() != '"') return Fail(TEXT("Expected a nonempty quoted Blueprint category."));
				++At;
			}
			else return Fail(TEXT("Expected BlueprintCallable, BlueprintPure or Category in UFUNCTION."));
			if (!Accept(TEXT(","))) break;
		}
		return (bCallable || Method.bPure || Fail(TEXT("Declare BlueprintCallable or BlueprintPure."))) && Expect(TEXT(")"));
	}

	bool TypeSpelling(FString& Type, int32 Depth = 0)
	{
		Type = Identifier();
		if (Type.IsEmpty()) return Fail(TEXT("Missing C++ type."));
		if (Accept(TEXT("<")))
		{
			if (Depth >= 2) return Fail(TEXT("Nested containers are not supported by Blueprint pins."));
			FString Inner;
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

	bool ReadType(FString& Type, bool bReturn, FClingMethodParameter* Param = nullptr)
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
		FEdGraphPinType Pin;
		return ClingScriptMethodEditor::MakeMethodPin(Type, Pin, Reason) || Fail(Reason);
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

	bool ReadParameters(FClingMethodSignature& Method)
	{
		if (!Expect(TEXT("("))) return false;
		if (Accept(TEXT(")"))) return true;
		TSet<FName> Names;
		bool bNeedDefault = false;
		do
		{
			FClingMethodParameter Param;
			const bool bInOut = Accept(TEXT("UPARAM"));
			if (bInOut && (!Expect(TEXT("(")) || !Expect(TEXT("ref")) || !Expect(TEXT(")")))) return false;
			const bool bConst = Accept(TEXT("const"));
			if (!ReadType(Param.Type, false, &Param)) return false;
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

	bool ReadSignature(FClingScriptDocument::FMember& Member)
	{
		Member.bMethod = true;
		if (!ReadSpecifiers(Member)) return false;
		Member.SpecifiersEnd = At;
		Skip();
		Member.SignatureBegin = At;
		if (!ReadType(Member.Type, true)) return false;
		Member.Name = Identifier();
		if (!ReadParameters(Member)) return false;
		const int32 Close = At;
		Member.bConst = Accept(TEXT("const"));
		Member.SignatureEnd = Member.bConst ? At : Close;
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
		return true;
	}
};
