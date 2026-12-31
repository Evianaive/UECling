#include "Asset/ClingDispatcherEdit.h"

#include "Asset/ClingMethodDeclarationReader.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "ClingScriptBlueprint.h"
#include "Kismet2/Kismet2NameValidators.h"
#include "Misc/Crc.h"

namespace ClingDispatcherEdit
{
using FSpecifiers = FClingPropertySpecifiers;
using FSpan = FSpecifiers::FOptionSpan;

struct FAccess
{
	const TCHAR* Name;
	uint64 Flag;
};
static constexpr FAccess Access[] = {
	{TEXT("BlueprintAssignable"), CPF_BlueprintAssignable},
	{TEXT("BlueprintCallable"), CPF_BlueprintCallable},
	{TEXT("BlueprintAuthorityOnly"), CPF_BlueprintAuthorityOnly}
};

static FString Quoted(const FString& Value)
{
	return TEXT("\"") + Value.Replace(TEXT("\\"), TEXT("\\\\")).Replace(TEXT("\""), TEXT("\\\"")) + TEXT("\"");
}

static FString NewOptions(uint64 Flags, const FString& Category)
{
	TArray<FString> Parts;
	for (const auto& Option : Access)
		if (Flags & Option.Flag) Parts.Add(Option.Name);
	if (!Category.IsEmpty()) Parts.Add(TEXT("Category = ") + Quoted(Category));
	return FString::Join(Parts, TEXT(", "));
}

// A comma may be inside metadata, comments or a quoted string. Only splice
// tokens owned by the form. Leave all other source, including trivia, intact.
static bool EditOptions(const FClingScriptDocument::FMember& Field, const FClingDispatcherEdit& Edit,
	FString& Updated, FString& Error)
{
	const FString OldCategory = Field.Property.Metadata.FindRef(TEXT("Category"));
	const bool bCategoryChanged = !Edit.Category.Equals(OldCategory, ESearchCase::CaseSensitive);
	if (!bCategoryChanged && Edit.Flags == (Field.Property.Flags & FSpecifiers::DelegateFlags)) return true;
	const FString& Text = Updated;
	FClingMethodDeclarationReader Reader(Text, Error);
	if (!Reader.Expect(TEXT("UPROPERTY"))) return false;
	FSpecifiers Parsed;
	TArray<FSpan> Spans;
	if (!Parsed.Read(Reader, FSpecifiers::EOwner::ScriptBlueprint, &Spans)) return false;

	// Track the separator immediately before each token. Removing consecutive
	// flags must not leave a trailing comma, even in the nested meta list.
	TArray<FSpan> Top, Nested;
	for (const auto& Span : Spans) (Span.bNested ? Nested : Top).Add(Span);
	struct FChange { int32 Begin, End; FString Replacement; };
	TArray<FChange> Changes;
	auto Filter = [&](const TArray<FSpan>& List, int32& Remaining)
	{
		int32 Kept = 0;
		for (int32 Index = 0; Index < List.Num(); ++Index)
		{
			const auto& Item = List[Index];
			bool bRemove = false;
			if (!Item.bNested)
				for (const auto& Option : Access)
					if (Item.Key == FName(Option.Name)) bRemove = !(Edit.Flags & Option.Flag);
			if (bCategoryChanged && Item.Key == TEXT("Category"))
			{
				Reader.At = Item.Begin;
				Reader.Identifier();
				if (!Reader.Expect(TEXT("="))) return false;
				Reader.Skip();
				if (Edit.Category.IsEmpty())
				{
					const FString Prefix = Text.Mid(Item.Begin, Reader.At - Item.Begin);
					if (Prefix.Contains(TEXT("//")) || Prefix.Contains(TEXT("/*")))
						return Reader.Fail(TEXT("Remove this commented category in C++ Source."));
					bRemove = true;
				}
				else Changes.Add({Reader.At, Item.End, Quoted(Edit.Category)});
			}
			if (Index > 0 && (bRemove || Kept == 0))
			{
				Reader.At = List[Index - 1].End;
				Reader.Skip();
				if (Reader.Peek() != ',') return Reader.Fail(TEXT("Cannot locate the UPROPERTY separator."));
				int32 End = Reader.At + 1;
				while (End < Item.Begin && (Text[End] == ' ' || Text[End] == '\t')) ++End;
				Changes.Add({Reader.At, End, {}});
			}
			if (bRemove) Changes.Add({Item.Begin, Item.End, {}});
			else ++Kept;
		}
		Remaining = Kept;
		return true;
	};
	int32 Remaining = 0;
	if (!Filter(Nested, Remaining) || !Filter(Top, Remaining)) return false;
	FString Extra = NewOptions(Edit.Flags & ~Field.Property.Flags, OldCategory.IsEmpty() ? Edit.Category : FString());
	if (!Extra.IsEmpty())
	{
		if (Remaining) Extra = TEXT(", ") + Extra;
		Changes.Add({Text.Len() - 1, Text.Len() - 1, MoveTemp(Extra)});
	}
	Changes.Sort([](const auto& L, const auto& R) { return L.Begin > R.Begin; });
	for (const auto& Change : Changes)
		Updated = Updated.Left(Change.Begin) + Change.Replacement + Updated.Mid(Change.End);
	return true;
}
}

bool FClingDispatcherEdit::Load(const UClingScriptBlueprint& Asset, const FClingScriptDocument& Doc, const FString& FieldName)
{
	const auto* Field = Doc.Find(FieldName);
	if (!Field || Field->bMethod || Field->bCppField) return false;
	const auto* D = Doc.FindDelegate(Field->Type);
	if (!D) return false;
	OriginalName = Name = Field->Name;
	Category = Field->Property.Metadata.FindRef(TEXT("Category"));
	Flags = Field->Property.Flags & FClingPropertySpecifiers::DelegateFlags;
	ExistingType = D->Type;
	Inputs = D->Inputs;
	bPublished = Asset.NewVariables.ContainsByPredicate([&](const auto& Var) { return Var.VarName == FName(*Name); });
	bNative = D->IsNative();
	bShared = Doc.Members.ContainsByPredicate([&](const auto& M) { return &M != Field && M.Type == ExistingType; });
	return true;
}

FString FClingDispatcherEdit::TypeName(const FClingScriptDocument& Doc) const
{
	// If two fields share a C++ type, changing one input list must not edit
	// the signature of the other dispatcher or its published listeners.
	if (const auto* D = Doc.FindDelegate(ExistingType))
	{
		if (!bShared || D->IsNative() || D->Signature.Equals(FClingScriptDelegate::Macro(D->Type, Inputs), ESearchCase::CaseSensitive))
			return D->Type;
	}
	// Referenced scripts emit declarations in the same translation unit.
	// Scope generated type names to the class, but keep user-written names.
	const FString Owner = Doc.DeclaredName.Mid(1);
	FString Base = TEXT("F") + Owner + (Owner.EndsWith(TEXT("_")) ? TEXT("") : TEXT("_")) + Name;
	const int32 Limit = FKismetNameValidator::GetMaximumNameLength();
	if (Base.Len() >= Limit - 6)
		Base = FString::Printf(TEXT("FEvent_%08X_%s"), FCrc::StrCrc32(*Base), *Name.Left(Limit - 24));
	FString Type = Base;
	for (int32 N = 2; Doc.FindDelegate(Type) || Doc.Find(Type); ++N) Type = Base + FString::FromInt(N);
	return Type;
}

bool FClingDispatcherEdit::PropertyText(const FClingScriptDocument& Doc, FString& Text, FString& Error) const
{
	if (const auto* Field = Doc.Find(OriginalName))
	{
		Text = Doc.Text.Mid(Field->DeclarationOffset, Field->SpecifiersEnd - Field->DeclarationOffset);
		return ClingDispatcherEdit::EditOptions(*Field, *this, Text, Error);
	}
	Text = TEXT("UPROPERTY(") + ClingDispatcherEdit::NewOptions(Flags, Category) + TEXT(")");
	return true;
}

bool FClingDispatcherEdit::Write(const UClingScriptBlueprint& Asset, const FClingScriptDocument& Doc,
	FString& Updated, FString& Error) const
{
	using namespace ClingDispatcherEdit;
	Error.Reset();
	auto Fail = [&](const FString& Message) { Error = Message; return false; };
	if (!FClingScriptDocument::Read(Asset).Equals(Doc.Text, ESearchCase::CaseSensitive))
		return Fail(TEXT("The source changed. Cancel and reopen the dispatcher."));
	const auto* Field = Doc.Find(OriginalName);
	if (!ClingScriptMethodEditor::IsMemberName(Name) ||
		Doc.Members.ContainsByPredicate([&](const auto& M) { return &M != Field && M.Name.Equals(Name, ESearchCase::IgnoreCase); }))
		return Fail(TEXT("Choose a unique C++ member name for the dispatcher."));
	if (Category.Contains(TEXT("\n")) || Category.Contains(TEXT("\r")))
		return Fail(TEXT("Enter a single-line category."));
	if (bPublished && !OriginalName.Equals(Name, ESearchCase::CaseSensitive))
		return Fail(TEXT("A published dispatcher keeps its original name."));
	if (!OriginalName.IsEmpty() && (!Field || Field->Type != ExistingType || Field->bMethod || Field->bCppField))
		return Fail(TEXT("The dispatcher declaration has changed. Reopen it from Members."));

	const auto* D = Doc.FindDelegate(ExistingType);
	if (!ExistingType.IsEmpty() && !D) return Fail(TEXT("Missing dispatcher declaration."));
	if (D && D->IsNative() && !(Flags & FSpecifiers::DelegateFlags))
		return Fail(TEXT("Keep at least one Blueprint dispatcher flag for an included delegate."));
	const FString Type = TypeName(Doc);
	const bool bDeclare = !D || D->Type != Type;
	const FString Signature = FClingScriptDelegate::Macro(Type, Inputs);
	if (CanEditInputs())
	{
		if (Signature.IsEmpty()) return Fail(TEXT("A dynamic multicast delegate accepts up to nine inputs."));
		for (const auto& Input : Inputs)
		{
			if (!ClingScriptMethodEditor::IsParameterName(Input.Name)) return Fail(TEXT("Invalid input name: ") + Input.Name);
			if (Input.Type.IsEmpty() || Input.Type.Contains(TEXT(",")) || (Input.bConstReference && Input.Type.EndsWith(TEXT("*"))))
				return Fail(TEXT("Use a Blueprint value type or const T& for ") + Input.Name + TEXT(". Maps and const pointer references are not supported."));
		}
	}
	if (bDeclare && (!ClingScriptMethodEditor::IsMemberName(Type) || ClingScriptMethodEditor::FindNativeMulticast(Type)))
		return Fail(TEXT("Choose a name that generates a unique delegate type or specify the type in C++ Source."));
	FString Property;
	if (!PropertyText(Doc, Property, Error)) return false;
	const FString NL = Doc.Text.Contains(TEXT("\r\n")) ? TEXT("\r\n") : TEXT("\n");
	FString Text = Doc.Text;
	if (!Field)
	{
		const FString Declaration = TEXT("\t") + Property + NL + TEXT("\t") + Type + TEXT(" ") + Name + TEXT(";") + NL;
		Text.InsertAt(Doc.InsertAt, NL + Declaration);
	}
	else
	{
		if (!Name.Equals(OriginalName, ESearchCase::CaseSensitive))
			Text = Text.Left(Field->SignatureBegin) + Name + Text.Mid(Field->SignatureEnd);
		if (bDeclare)
		{
			FClingMethodDeclarationReader Reader(Doc.Text, Error);
			Reader.At = Field->SpecifiersEnd;
			Reader.Skip();
			const int32 Begin = Reader.At;
			if (!Reader.Expect(*Field->Type)) return false;
			Text = Text.Left(Begin) + Type + Text.Mid(Reader.At);
		}
		Text = Text.Left(Field->DeclarationOffset) + Property + Text.Mid(Field->SpecifiersEnd);
	}
	if (bDeclare)
	{
		Text.InsertAt(Doc.DelegateInsertAt, Signature + TEXT(";") + NL + NL);
	}
	else if (!D->IsNative() && !Signature.Equals(D->Signature, ESearchCase::CaseSensitive))
	{
		if (!CanEditInputs()) return Fail(TEXT("Keep this signature or create a new dispatcher."));
		const FString Previous = Text.Mid(D->Begin, D->End - D->Begin);
		if (Previous.Contains(TEXT("//")) || Previous.Contains(TEXT("/*")))
			return Fail(TEXT("Edit this macro in C++ Source to preserve its embedded comments."));
		Text = Text.Left(D->Begin) + Signature + Text.Mid(D->End);
	}

	// Use the compiler's parser on the complete edit before touching the asset.
	FClingScriptDocument Check;
	if (!FClingScriptDocument::Parse(Asset, Text, Check, Error)) return false;
	const auto* Result = Check.Find(Name);
	const auto* Delegate = Check.FindDelegate(Type);
	if (!Result || Result->Type != Type || !Delegate || Delegate->Inputs.Num() != Inputs.Num() ||
		Check.Members.Num() != Doc.Members.Num() + (Field ? 0 : 1) ||
		(Result->Property.Flags & FSpecifiers::DelegateFlags) != Flags ||
		!Result->Property.Metadata.FindRef(TEXT("Category")).Equals(Category, ESearchCase::CaseSensitive))
		return Fail(TEXT("The source does not describe the requested dispatcher."));
	Updated = Text.Equals(Doc.Text, ESearchCase::CaseSensitive) ? Text : Check.WithTypeIncludes(*Result);
	return true;
}
