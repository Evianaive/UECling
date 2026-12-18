#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingScriptDefaults.h"
#include "ClingScriptBlueprint.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/Kismet2NameValidators.h"

namespace ClingScriptDeclaration
{
static FString ParentName(const UClingScriptBlueprint& Asset)
{
	const UClass* Parent = Asset.ParentClass;
	return Parent ? FString(Parent->GetPrefixCPP()) + Parent->GetName() : TEXT("UObject");
}

// A logical class name independent of the package path. Renaming the asset
// must not invalidate a saved draft or require rewriting a user's comments.
static FString ClassName(const UClingScriptBlueprint& Asset)
{
	return ParentName(Asset).Left(1) + TEXT("Script");
}

static FString FieldType(const FBPVariableDescription& Variable)
{
	for (const FString& Type : ClingScriptMethodEditor::Types())
	{
		FEdGraphPinType Pin;
		if (ClingScriptMethodEditor::MakePin(Type, Pin) && Variable.VarType == Pin) return Type;
	}
	return {};
}

static FString MethodText(const FString& Name, const FString& Body)
{
	return FString::Printf(TEXT("\tUFUNCTION(BlueprintCallable)\n\tint32 %s(int32 Value)\n\t{\n%s\n\t}\n"), *Name, *Body);
}

static FString FieldText(const FString& Type, const FString& Name, const FString& Initializer)
{
	return FString::Printf(TEXT("\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\t%s %s%s;\n"), *Type, *Name,
		Initializer.IsEmpty() ? TEXT("") : *(TEXT(" = ") + Initializer));
}

// Only tokenize the declaration envelope. In bodies and initializers ignore
// delimiters in comments, character literals, strings and C++ raw strings.
struct FReader
{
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

	void Skip()
	{
		for (;;)
		{
			if (FChar::IsWhitespace(Peek())) { ++At; continue; }
			if (Peek() != '/') return;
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
				if (!Peek()) { Fail(TEXT("Unclosed block comment.")); return; }
				At += 2;
			}
			else return;
		}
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

	bool ReadMethod(FClingScriptDocument::FMember& Member)
	{
		Member.bMethod = true;
		Member.Type = TEXT("int32");
		if (!Expect(TEXT("(")) || !Expect(TEXT("BlueprintCallable")) || !Expect(TEXT(")")) ||
			!Expect(TEXT("int32"))) return false;
		Member.Name = Identifier();
		if (!Expect(TEXT("(")) || !Expect(TEXT("int32")) || !Expect(TEXT("Value")) ||
			!Expect(TEXT(")")) || !Expect(TEXT("{"))) return false;
		// Exclude the surrounding line breaks only. Never trim the user's body.
		if (Peek() == '\r' && Peek(1) == '\n') At += 2;
		else if (Peek() == '\n') ++At;
		Member.Begin = At;
		Member.Line = Line(At);
		if (!ScanUntil('}')) return false;
		Member.End = At;
		int32 I = At;
		while (I > Member.Begin && (Source[I - 1] == ' ' || Source[I - 1] == '\t')) --I;
		if (I > Member.Begin && Source[I - 1] == '\n')
		{
			Member.End = I - 1;
			if (Member.End > Member.Begin && Source[Member.End - 1] == '\r') --Member.End;
		}
		++At;
		return true;
	}

	bool ReadField(FClingScriptDocument::FMember& Member)
	{
		if (!Expect(TEXT("(")) || !Expect(TEXT("EditAnywhere")) || !Expect(TEXT(",")) ||
			!Expect(TEXT("BlueprintReadWrite")) || !Expect(TEXT(")"))) return false;
		Member.Type = Identifier();
		if (!ClingScriptMethodEditor::Types().Contains(Member.Type))
			return Fail(TEXT("Unsupported Blueprint field type: ") + Member.Type);
		Member.Name = Identifier();
		Member.Line = Line(At);
		Member.Begin = Member.End = At;
		if (Accept(TEXT("=")))
		{
			Member.bHasInitializer = true;
			Skip();
			Member.Begin = At;
			if (!ScanUntil(';', &Member.End)) return false;
			FClingScriptDefault Initial;
			if (!Initial.Parse(Member.Type, Source.Mid(Member.Begin, Member.End - Member.Begin)))
				return Fail(TEXT("Expected a literal default for ") + Member.Type + TEXT(" ") + Member.Name + TEXT("."));
		}
		return Expect(TEXT(";"));
	}

	bool Read(const UClingScriptBlueprint& Asset, FClingScriptDocument& Doc)
	{
		Skip();
		while (Peek() == '#')
		{
			++At;
			if (!Expect(TEXT("include"))) return false;
			Skip();
			if (Peek() != '"' && Peek() != '<') return Fail(TEXT("Expected a literal include path."));
			const TCHAR End = Peek() == '"' ? '"' : '>';
			++At;
			while (Peek() && Peek() != End && Peek() != '\n') ++At;
			if (Peek() != End) return Fail(TEXT("Unclosed include path."));
			++At;
			Skip();
		}
		Doc.Includes = Source.Left(At);
		if (!Expect(TEXT("UCLASS")) || !Expect(TEXT("(")) || !Expect(TEXT(")")) ||
			!Expect(TEXT("class")) || !Expect(*ClassName(Asset)) || !Expect(TEXT(":")) ||
			!Expect(TEXT("public")) || !Expect(*ParentName(Asset)) || !Expect(TEXT("{")) ||
			!Expect(TEXT("GENERATED_BODY")) || !Expect(TEXT("(")) || !Expect(TEXT(")")) ||
			!Expect(TEXT("public")) || !Expect(TEXT(":"))) return false;
		TSet<FName> Names;
		for (;;)
		{
			Skip();
			if (Peek() == '}') break;
			FClingScriptDocument::FMember Member;
			Member.DeclarationLine = Line(At);
			Member.DeclarationOffset = At;
			if (Accept(TEXT("UPROPERTY")))
			{
				if (!ReadField(Member)) return false;
			}
			else if (Accept(TEXT("UFUNCTION")))
			{
				if (!ReadMethod(Member)) return false;
			}
			else return Fail(TEXT("Expected UPROPERTY, UFUNCTION or the end of the class. Only reflected members are supported."));

			if (!ClingScriptMethodEditor::IsMemberName(Member.Name)) return Fail(TEXT("Invalid or reserved C++ member name: ") + Member.Name);
			const FName Key(*Member.Name);
			if (Key == UEdGraphSchema_K2::FN_UserConstructionScript) return Fail(TEXT("Construction Script is reserved."));
			if (Names.Contains(Key)) return Fail(TEXT("Duplicate Blueprint member: ") + Member.Name);
			Names.Add(Key);
			const bool bKnownField = Asset.NewVariables.ContainsByPredicate([&](const FBPVariableDescription& V) { return V.VarName == Key; });
			const bool bKnownGraph = Asset.FunctionGraphs.ContainsByPredicate([&](const UEdGraph* G) { return G && G->GetFName() == Key; });
			if (!bKnownField && !bKnownGraph && FKismetNameValidator(&Asset).IsValid(Member.Name) != EValidatorResult::Ok)
				return Fail(TEXT("This name conflicts with a Blueprint member: ") + Member.Name);
			Doc.Members.Add(MoveTemp(Member));
		}
		Doc.InsertAt = At++;
		if (!Expect(TEXT(";"))) return false;
		Skip();
		if (At != Source.Len()) return Fail(TEXT("Unexpected code after the class."));
		if (!Error.IsEmpty()) return false;
		const auto* Primary = Doc.Find(TEXT("Evaluate"));
		if (!Primary || !Primary->bMethod) return Fail(TEXT("Keep int32 Evaluate(int32 Value)."));
		// Do not infer a rename from unrelated text. An incorrect guess destroys
		// Blueprint pin references and any saved value attached to the old GUID.
		for (const FBPVariableDescription& Variable : Asset.NewVariables)
		{
			const auto* Field = Doc.Find(Variable.VarName.ToString());
			if (!Field || Field->bMethod || Field->Type != FieldType(Variable))
				return Fail(TEXT("Keep the name and type of published property ") + Variable.VarName.ToString() + TEXT("."));
		}
		for (const UEdGraph* Graph : Asset.FunctionGraphs)
		{
			if (!Graph || Graph->GetFName() == UEdGraphSchema_K2::FN_UserConstructionScript) continue;
			const auto* Method = Doc.Find(Graph->GetName());
			if (!Method || !Method->bMethod) return Fail(TEXT("Keep the published method ") + Graph->GetName() + TEXT("."));
		}
		return true;
	}
};
}

FString FClingScriptDocument::FMember::Signature() const
{
	return Type + TEXT(" ") + Name + (bMethod ? TEXT("(int32 Value)") : TEXT(""));
}

const FClingScriptDocument::FMember* FClingScriptDocument::Find(const FString& Name) const
{
	return Members.FindByPredicate([&](const FMember& M) { return M.Name == Name; });
}

const FClingScriptDocument::FMember* FClingScriptDocument::AtLine(int32 Line) const
{
	const FMember* Found = nullptr;
	for (const auto& M : Members)
	{
		if (M.DeclarationLine > Line) break;
		Found = &M;
	}
	return Found;
}

FString FClingScriptDocument::Content(const FMember& Member) const
{
	return Text.Mid(Member.Begin, Member.End - Member.Begin);
}

FString FClingScriptDocument::Replace(const FMember& Member, const FString& NewContent) const
{
	const FString Prefix = !Member.bMethod && !Member.bHasInitializer && !NewContent.IsEmpty() ? TEXT(" = ") : TEXT("");
	return Text.Left(Member.Begin) + Prefix + NewContent + Text.Mid(Member.End);
}

FString FClingScriptDocument::Append(const FString& Type, const FString& Name, bool bMethod) const
{
	using namespace ClingScriptDeclaration;
	const FString NewMember = bMethod ? MethodText(Name, TEXT("\t\treturn Value;")) : FieldText(Type, Name, FClingScriptDefault().Literal(Type));
	// Keep variables grouped above the first function in a new document. Do
	// not move existing comments when the user has chosen another ordering.
	if (!bMethod)
	{
		const auto* FirstMethod = Members.FindByPredicate([](const FMember& M) { return M.bMethod; });
		if (FirstMethod)
		{
			int32 Index = FirstMethod->DeclarationOffset;
			while (Index > 0 && (Text[Index - 1] == ' ' || Text[Index - 1] == '\t')) --Index;
			if (Index > 0 && Text[Index - 1] == '\n')
				return Text.Left(Index) + NewMember + TEXT("\n") + Text.Mid(Index);
		}
	}
	return Text.Left(InsertAt) + TEXT("\n") + NewMember + Text.Mid(InsertAt);
}

FString FClingScriptDocument::Read(const UClingScriptBlueprint& Asset)
{
	using namespace ClingScriptDeclaration;
	if (Asset.bHasMethodDraft) return Asset.MethodDraft;
	if (!Asset.MethodDocument.IsEmpty()) return Asset.MethodDocument;
	FString Result = FString::Printf(TEXT("UCLASS()\nclass %s : public %s\n{\n\tGENERATED_BODY()\n\npublic:\n"),
		*ClassName(Asset), *ParentName(Asset));
	for (const auto& Variable : Asset.NewVariables)
	{
		const FString Type = FieldType(Variable);
		const FString Name = Variable.VarName.ToString();
		FClingScriptDefault Initial;
		Initial.Read(Asset, Variable.VarName, Type);
		Result += FieldText(Type, Name, Initial.Literal(Type)) + TEXT("\n");
	}
	return Result + MethodText(TEXT("Evaluate"), Asset.SourceCode) + TEXT("};\n");
}

bool FClingScriptDocument::Parse(const UClingScriptBlueprint& Asset, const FString& Text, FClingScriptDocument& Out, FString& Error)
{
	Error.Reset();
	FClingScriptDocument Candidate;
	ClingScriptDeclaration::FReader Reader{Text, Error};
	if (!Reader.Read(Asset, Candidate)) return false;
	Candidate.Text = Text;
	Out = MoveTemp(Candidate);
	return true;
}
