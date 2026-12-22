#include "Asset/ClingNativeProperties.h"

#include "Asset/ClingScriptDeclarationReader.h"
#include "Asset/ClingScriptDefaults.h"
#include "Asset/ClingScriptMethodEditor.h"

namespace ClingNativeProperties
{
const TArray<FString>& Types()
{
	static const TArray<FString> Values = {TEXT("int32"), TEXT("float"), TEXT("bool"), TEXT("double"), TEXT("uint8"),
		TEXT("int64"), TEXT("FString"), TEXT("FName"), TEXT("FText"), TEXT("FVector"), TEXT("FVector2D"),
		TEXT("FRotator"), TEXT("FColor"), TEXT("FLinearColor"), TEXT("FComponentReference")};
	return Values;
}

const TArray<FString>& EditModes()
{
	static const TArray<FString> Values = {TEXT("EditDefaultsOnly"), TEXT("EditAnywhere"), TEXT("EditInstanceOnly"),
		TEXT("VisibleDefaultsOnly"), TEXT("VisibleAnywhere"), TEXT("VisibleInstanceOnly"), TEXT("")};
	return Values;
}

const TArray<FString>& BlueprintModes()
{
	static const TArray<FString> Values = {TEXT("BlueprintReadOnly"), TEXT("BlueprintReadWrite"), TEXT("")};
	return Values;
}

FString DefaultFor(const FString& Type)
{
	return Type == TEXT("FComponentReference") ? FString() : FClingScriptDefault().Literal(Type);
}

namespace
{
struct FToken
{
	FString Word;
	int32 Begin;
	int32 End;
	int32 Match = INDEX_NONE;
};

bool ValidLiteral(const FString& Type, const FString& Initial)
{
	return Initial.IsEmpty() || (Type == TEXT("FName") && Initial == TEXT("NAME_None")) ||
		(Type != TEXT("FComponentReference") && FClingScriptDefault().Parse(Type, Initial));
}

// Keep exact offsets, including those of the tokens on either side of
// comments. Match pairs before attempting an edit in an incomplete draft.
struct FScanner : FClingScriptDeclarationReader
{
	using FClingScriptDeclarationReader::FClingScriptDeclarationReader;
	TArray<FToken> Tokens;

	bool Scan()
	{
		TArray<int32> Brackets;
		while (Peek())
		{
			Skip();
			if (!Peek()) break;
			const int32 Start = At;
			const TCHAR C = Peek();
			if (C == '#')
			{
				do
				{
					while (Peek() && Peek() != '\n') ++At;
					if (Peek()) ++At;
				} while (Peek() && (Peek(-2) == '\\' || (Peek(-2) == '\r' && Peek(-3) == '\\')));
				Tokens.Add({TEXT("#"), Start, At});
				continue;
			}
			// Keep prefixed raw strings opaque as well. Their contents may
			// themselves include C++ quotes, braces and UPROPERTY examples.
			const int32 Prefix = C == 'u' && Peek(1) == '8' ? 2 : (C == 'u' || C == 'U' || C == 'L' ? 1 : 0);
			if (Peek(Prefix) == 'R' && Peek(Prefix + 1) == '"') At += Prefix;
			if (C == '"' || C == '\'' || (Peek() == 'R' && Peek(1) == '"'))
			{
				if (!Quoted()) return false;
			}
			else if (FChar::IsDigit(C))
			{
				while (FChar::IsAlnum(Peek()) || Peek() == '_' || Peek() == '\'') ++At;
			}
			else if (!Identifier().Len()) ++At;

			const int32 Id = Tokens.Add({Source.Mid(Start, At - Start), Start, At});
			if (C == '(' || C == '[' || C == '{') Brackets.Add(Id);
			else if (C == ')' || C == ']' || C == '}')
			{
				if (Brackets.IsEmpty()) return Fail(TEXT("Unexpected closing bracket."));
				const int32 Open = Brackets.Pop();
				if (Source[Tokens[Open].Begin] != (C == ')' ? '(' : C == ']' ? '[' : '{'))
					return Fail(TEXT("Mismatched brackets."));
				Tokens[Open].Match = Id;
			}
		}
		return Error.IsEmpty() && (Brackets.IsEmpty() || Fail(TEXT("Finish the open declaration before editing properties.")));
	}

	int32 Next(int32 I) const { return FMath::Max(I, Tokens[I].Match) + 1; }

	bool ReadOptions(FField& Field, int32 Start, int32 End) const
	{
		FDeclaration& V = Field.Value;
		V.Edit.Reset();
		V.Blueprint.Reset();
		V.Category.Reset();
		// Never normalize away a comment inside a specifier list.
		const FString Options = Source.Mid(Field.SpecStart, Field.SpecEnd - Field.SpecStart);
		bool bSimple = !Options.Contains(TEXT("/*")) && !Options.Contains(TEXT("//"));
		for (int32 I = Start; I < End;)
		{
			int32 J = I;
			while (J < End && Tokens[J].Word != TEXT(",")) J = Next(J);
			if (J <= I || J > End) return false;
			const FString& Key = Tokens[I].Word;
			if (J == I + 1 && EditModes().Contains(Key) && V.Edit.IsEmpty()) V.Edit = Key;
			else if (J == I + 1 && BlueprintModes().Contains(Key) && V.Blueprint.IsEmpty()) V.Blueprint = Key;
			else if (Key == TEXT("Category") && V.Category.IsEmpty() && J == I + 3 && Tokens[I + 1].Word == TEXT("="))
			{
				V.Category = Tokens[I + 2].Word;
				if (V.Category.StartsWith(TEXT("\""))) V.Category = V.Category.Mid(1, V.Category.Len() - 2);
				if (V.Category.Contains(TEXT("\\")) || V.Category.Contains(TEXT("\""))) bSimple = false;
			}
			else
			{
				// Preserve unknown semantics in the source. Only carry along
				// independent options when the panel rewrites this macro.
				if (Key != TEXT("meta") && Key != TEXT("SaveGame") && Key != TEXT("Transient")) bSimple = false;
				Field.Extra.Add(Source.Mid(Tokens[I].Begin, Tokens[J - 1].End - Tokens[I].Begin));
			}
			I = J + 1;
		}
		return bSimple;
	}

	bool ReadBody(FDocument& Doc, int32 Start, int32 End)
	{
		bool bPublic = false, bGenerated = false;
		for (int32 I = Start; I < End; I = Next(I))
		{
			const FToken& T = Tokens[I];
			const FString& W = T.Word;
			if (W == TEXT("GENERATED_BODY") || W == TEXT("GENERATED_UCLASS_BODY")) bGenerated = true;
			if ((W == TEXT("public") || W == TEXT("private") || W == TEXT("protected")) &&
				I + 1 < End && Tokens[I + 1].Word == TEXT(":"))
			{
				bPublic = W == TEXT("public");
				continue;
			}
			if (W == TEXT("UPROPERTY"))
			{
				At = T.Begin;
				if (I + 1 >= End || Tokens[I + 1].Word != TEXT("(")) return Fail(TEXT("Finish the UPROPERTY declaration."));
				const int32 Close = Tokens[I + 1].Match;
				const int32 Type = Close + 1;
				int32 Semi = Type, Split = INDEX_NONE;
				for (; Semi < End && Tokens[Semi].Word != TEXT(";"); Semi = Next(Semi))
				{
					const FString& Part = Tokens[Semi].Word;
					if (Part == TEXT("UPROPERTY") || Part == TEXT("UFUNCTION")) break;
					if (Split == INDEX_NONE && (Part == TEXT("=") || Part == TEXT("{"))) Split = Semi;
				}
				if (Semi >= End || Tokens[Semi].Word != TEXT(";") || Semi < Type + 2)
					return Fail(TEXT("Finish the property and its semicolon."));
				const int32 Name = (Split == INDEX_NONE ? Semi : Split) - 1;
				if (Name <= Type || (Split != INDEX_NONE && Split + 1 >= Semi && Tokens[Split].Word == TEXT("=")))
					return Fail(TEXT("Finish the property name and default."));
				FField& Field = Doc.Fields.AddDefaulted_GetRef();
				Field.Begin = T.Begin;
				Field.Line = Line(T.Begin) - 1;
				Field.SpecStart = Tokens[I + 1].End;
				Field.SpecEnd = Tokens[Close].Begin;
				const bool bOptions = ReadOptions(Field, I + 2, Close);
				FDeclaration& V = Field.Value;
				V.Type = Source.Mid(Tokens[Type].Begin, Tokens[Name - 1].End - Tokens[Type].Begin);
				V.Name = Tokens[Name].Word;
				Field.InitialStart = Field.InitialEnd = Tokens[Name].End;
				V.Initial.Reset();
				if (Split != INDEX_NONE)
				{
					Field.InitialEnd = Tokens[Semi - 1].End;
					const int32 First = Tokens[Split].Word == TEXT("=") ? Split + 1 : Split;
					V.Initial = Source.Mid(Tokens[First].Begin, Field.InitialEnd - Tokens[First].Begin);
				}
				const FString Full = Source.Mid(Field.InitialStart, Field.InitialEnd - Field.InitialStart);
				Field.bEditable = bPublic && bOptions && Name == Type + 1 && Types().Contains(V.Type) &&
					ClingScriptMethodEditor::IsMemberName(V.Name) && !Full.Contains(TEXT("/*")) &&
					!Full.Contains(TEXT("//")) && ValidLiteral(V.Type, V.Initial);
				Doc.Members.Add(V.Name.ToLower());
				I = Semi;
			}
			else if (FChar::IsAlpha(W[0])) Doc.Members.Add(W.ToLower());
		}
		if (!bGenerated) return Fail(TEXT("Missing GENERATED_BODY in the selected class."));
		Doc.InsertAt = Tokens[End].Begin;
		Doc.bAddPublic = !bPublic;
		return true;
	}

	bool ReadClass(FDocument& Doc)
	{
		int32 Conditional = 0;
		for (int32 I = 0; I < Tokens.Num(); I = Next(I))
		{
			if (Tokens[I].Word == TEXT("#"))
			{
				At = Tokens[I].Begin + 1;
				const FString What = Identifier();
				if (What == TEXT("if") || What == TEXT("ifdef") || What == TEXT("ifndef")) ++Conditional;
				if (What == TEXT("endif")) --Conditional;
				continue;
			}
			if (Tokens[I].Word != TEXT("UCLASS") || !Tokens.IsValidIndex(I + 1) || Tokens[I + 1].Word != TEXT("(")) continue;
			const int32 Class = Next(I + 1);
			if (!Tokens.IsValidIndex(Class) || Tokens[Class].Word != TEXT("class")) continue;
			int32 Open = Class + 1;
			bool bTarget = false;
			for (; Open < Tokens.Num() && Tokens[Open].Word != TEXT("{") && Tokens[Open].Word != TEXT(";"); Open = Next(Open))
			{
				if (Tokens[Open].Word == Doc.ClassName && Tokens.IsValidIndex(Open + 1) &&
					(Tokens[Open + 1].Word == TEXT(":") || Tokens[Open + 1].Word == TEXT("final"))) bTarget = true;
			}
			if (!bTarget || Open >= Tokens.Num() || Tokens[Open].Word != TEXT("{")) continue;
			At = Tokens[I].Begin;
			if (Doc.InsertAt != INDEX_NONE) return Fail(TEXT("Ambiguous class definition."));
			const int32 End = Tokens[Open].Match;
			if (!Tokens.IsValidIndex(End + 1) || Tokens[End + 1].Word != TEXT(";")) return Fail(TEXT("Finish the class with };"));
			if (Conditional != 0) return Fail(TEXT("Edit conditionally compiled classes directly in C++."));
			for (int32 J = Class; J < End; ++J)
				if (Tokens[J].Word == TEXT("#")) return Fail(TEXT("Edit classes with preprocessor directives in C++."));
			if (!ReadBody(Doc, Open + 1, End)) return false;
			I = End;
		}
		return Doc.InsertAt != INDEX_NONE || Fail(TEXT("No complete UCLASS definition for ") + Doc.ClassName + TEXT("."));
	}
};
}

bool FDocument::Read(const FString& Header, const FString& Class)
{
	*this = FDocument();
	Source = Header;
	ClassName = Class;
	FScanner Scanner(Source, Error);
	if (Scanner.Scan() && Scanner.ReadClass(*this)) return true;
	Fields.Reset();
	InsertAt = INDEX_NONE;
	return false;
}

bool FDocument::Apply(int32 Index, const FDeclaration& V, FString& Out, FString& Reason) const
{
	Reason.Reset();
	const FField* Field = Fields.IsValidIndex(Index) ? &Fields[Index] : nullptr;
	if (InsertAt == INDEX_NONE || (!Field && Index != INDEX_NONE) || (Field && !Field->bEditable))
		Reason = TEXT("This declaration must be edited directly in C++.");
	else if (Field && (Field->Value.Name != V.Name || Field->Value.Type != V.Type))
		Reason = TEXT("Rename or change a published type directly in C++ and update its uses.");
	else if (!ClingScriptMethodEditor::IsMemberName(V.Name) || V.Name == ClassName)
		Reason = TEXT("Enter a C++ member name, for example MaxHealth.");
	else if (!Field && Members.Contains(V.Name.ToLower()))
		Reason = TEXT("The name is already in use in this class.");
	else if (!Types().Contains(V.Type) || !EditModes().Contains(V.Edit) || !BlueprintModes().Contains(V.Blueprint))
		Reason = TEXT("Unsupported type or property specifier.");
	else if (V.Category.Contains(TEXT("\"")) || V.Category.Contains(TEXT("\\")) || V.Category.Contains(TEXT("\r")) ||
		V.Category.Contains(TEXT("\n")) || V.Category.Contains(TEXT("//")) || V.Category.Contains(TEXT("/*")))
		Reason = TEXT("Choose a category without quotes, slashes or line breaks.");
	else if (!ValidLiteral(V.Type, V.Initial))
		Reason = TEXT("Use a C++ literal such as ") + DefaultFor(V.Type) + TEXT(", or edit an expression in the header.");
	if (!Reason.IsEmpty()) return false;

	TArray<FString> Options;
	if (!V.Edit.IsEmpty()) Options.Add(V.Edit);
	if (!V.Blueprint.IsEmpty()) Options.Add(V.Blueprint);
	if (!V.Category.IsEmpty()) Options.Add(TEXT("Category=\"") + V.Category + TEXT("\""));
	if (Field) Options.Append(Field->Extra);
	const FString Macro = FString::Join(Options, TEXT(", "));
	const FString Init = V.Initial.IsEmpty() ? FString() : TEXT(" = ") + V.Initial;
	FString Updated = Source;
	if (Field)
	{
		if (V.Initial != Field->Value.Initial)
		{
			Updated.RemoveAt(Field->InitialStart, Field->InitialEnd - Field->InitialStart);
			Updated.InsertAt(Field->InitialStart, Init);
		}
		if (V.Edit != Field->Value.Edit || V.Blueprint != Field->Value.Blueprint || V.Category != Field->Value.Category)
		{
			Updated.RemoveAt(Field->SpecStart, Field->SpecEnd - Field->SpecStart);
			Updated.InsertAt(Field->SpecStart, Macro);
		}
	}
	else
	{
		const FString NL = Source.Contains(TEXT("\r\n")) ? TEXT("\r\n") : TEXT("\n");
		int32 Pos = InsertAt;
		while (Pos > 0 && (Source[Pos - 1] == ' ' || Source[Pos - 1] == '\t')) --Pos;
		const FString Indent = Source.Mid(Pos, InsertAt - Pos);
		const FString Tab = Indent + (Source.Contains(TEXT("\n    ")) && !Source.Contains(TEXT("\n\t")) ? TEXT("    ") : TEXT("\t"));
		FString Lines = NL;
		if (bAddPublic) Lines += Indent + TEXT("public:") + NL;
		Lines += Tab + TEXT("UPROPERTY(") + Macro + TEXT(")") + NL + Tab + V.Type + TEXT(" ") + V.Name + Init + TEXT(";") + NL;
		Updated.InsertAt(Pos, Lines);
	}

	// Ensure an edit still describes precisely one public declaration in
	// this class before sending it back to the shared editor buffer.
	FDocument After;
	const int32 Target = Field ? Index : Fields.Num();
	if (!After.Read(Updated, ClassName) || After.Fields.Num() != Fields.Num() + (Field ? 0 : 1) ||
		!After.Fields[Target].bEditable || After.Fields[Target].Value.Name != V.Name ||
		After.Fields[Target].Value.Type != V.Type || After.Fields[Target].Value.Initial != V.Initial)
	{
		Reason = TEXT("The edit could not be represented safely. Edit it directly in C++.");
		return false;
	}
	Out = MoveTemp(Updated);
	return true;
}
}
