#include "Asset/ClingStructDocument.h"

#include "Asset/ClingScriptDeclarationReader.h"
#include "Asset/ClingScriptDefaults.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ScopedTransaction.h"
#include "UObject/Package.h"
#include "UObject/UObjectIterator.h"

namespace ClingStructText
{
using namespace ClingScriptStructPrivate;

static FString TypeName(const UClingScriptStruct& Asset)
{
	return Asset.CppType.IsEmpty() ? SuggestedType(Asset.GetPackage()->GetName()) : Asset.CppType;
}

static bool ResolveNested(const FString& Type, TSoftObjectPtr<UClingScriptStruct>& Out, FString& Error)
{
	// Use loaded (possibly unsaved) definitions before registry tags. Never
	// infer a dependency from a coincidentally matching file basename.
	TSet<FSoftObjectPath> Seen, Matches;
	for (TObjectIterator<UClingScriptStruct> It; It; ++It)
	{
		if (!It->IsAsset() || !It->GetPackage()->GetName().StartsWith(TEXT("/Game/"))) continue;
		const FSoftObjectPath Path(*It);
		Seen.Add(Path);
		if (TypeName(**It) == Type) Matches.Add(Path);
	}
	TArray<FAssetData> Candidates;
	auto& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	Registry.GetAssetsByClass(UClingScriptStruct::StaticClass()->GetClassPathName(), Candidates);
	for (const FAssetData& Data : Candidates)
	{
		const auto Path = Data.GetSoftObjectPath();
		if (Seen.Contains(Path) || !Data.PackageName.ToString().StartsWith(TEXT("/Game/"))) continue;
		FString Cpp;
		Data.GetTagValue(GET_MEMBER_NAME_CHECKED(UClingScriptStruct, CppType), Cpp);
		if (Cpp.IsEmpty()) Cpp = SuggestedType(Data.PackageName.ToString());
		if (Cpp == Type) Matches.Add(Path);
	}
	if (Matches.Num() != 1)
	{
		Error = (Matches.IsEmpty() ? TEXT("Unknown Script Struct type ") : TEXT("Ambiguous Script Struct type ")) + Type;
		return false;
	}
	Out = TSoftObjectPtr<UClingScriptStruct>(*Matches.CreateConstIterator());
	return true;
}

struct FRange
{
	int32 Start = 0;
	int32 End = 0;
	FString Value(const FString& Text) const { return Text.Mid(Start, End - Start); }
};

struct FFieldRange
{
	FRange Whole, Type, Name, Initializer;
	FString Element;
	bool bArray = false;
	bool bDefault = false;

	FString DeclaredType() const { return bArray ? TEXT("TArray<") + Element + TEXT(">") : Element; }
};

struct FReader : FClingScriptDeclarationReader
{
	using FClingScriptDeclarationReader::FClingScriptDeclarationReader;
	FRange Type;
	int32 FirstField = 0;
	int32 Tail = 0;
	TArray<FFieldRange> Fields;

	bool ReadField(FFieldRange& Field)
	{
		Field.Whole.Start = At;
		if (!Expect(TEXT("UPROPERTY")) || !Expect(TEXT("(")) || !Expect(TEXT("EditAnywhere")) ||
			!Expect(TEXT(",")) || !Expect(TEXT("BlueprintReadWrite"))) return false;
		if (Accept(TEXT(",")) && (!Expect(TEXT("Category")) || !Expect(TEXT("=")) || !Expect(TEXT("\"Script\"")))) return false;
		if (!Expect(TEXT(")"))) return false;
		Skip();
		Field.Type.Start = At;
		Field.bArray = Accept(TEXT("TArray"));
		if (Field.bArray && !Expect(TEXT("<"))) return false;
		Field.Element = Identifier();
		if (Field.Element.IsEmpty()) return Fail(TEXT("Missing field type."));
		if (Field.bArray && !Expect(TEXT(">"))) return false;
		Field.Type.End = At;
		Skip();
		Field.Name.Start = At;
		Identifier();
		Field.Name.End = At;
		Field.bDefault = Accept(TEXT("="));
		if (Field.bDefault)
		{
			Skip();
			Field.Initializer.Start = At;
			if (!ScanUntil(';', &Field.Initializer.End)) return false;
		}
		if (!Expect(TEXT(";"))) return false;
		// Keep a trailing line comment with the preceding member on a reorder.
		int32 I = At;
		while (Source.IsValidIndex(I) && (Source[I] == ' ' || Source[I] == '\t')) ++I;
		if (Source.IsValidIndex(I + 1) && Source[I] == '/' && Source[I + 1] == '/')
		{
			At = I;
			while (Peek() && Peek() != '\n') ++At;
		}
		Field.Whole.End = At;
		return true;
	}

	bool Parse()
	{
		if (!Expect(TEXT("USTRUCT")) || !Expect(TEXT("(")) || !Expect(TEXT("BlueprintType")) || !Expect(TEXT(")")) ||
			!Expect(TEXT("struct"))) return false;
		Skip();
		Type.Start = At;
		Identifier();
		Type.End = At;
		if (!Expect(TEXT("{")) || !Expect(TEXT("GENERATED_BODY")) || !Expect(TEXT("(")) || !Expect(TEXT(")"))) return false;
		FirstField = At;
		for (;;)
		{
			Tail = At;
			Skip();
			if (Peek() == '}') break;
			At = Tail;
			if (!ReadField(Fields.AddDefaulted_GetRef())) return false;
		}
		++At;
		if (!Expect(TEXT(";"))) return false;
		Skip();
		if (At != Source.Len()) return Fail(TEXT("Expected the end of the structure."));
		return Error.IsEmpty();
	}

	bool Decode(const UClingScriptStruct& Asset, TArray<FClingStructField>& Values, TMap<FName, FString>& Proposed)
	{
		const FString Cpp = Type.Value(Source);
		if (!IsIdentifier(Cpp) || Cpp.Len() < 2 || Cpp[0] != 'F' || !FChar::IsUpper(Cpp[1]))
			return Fail(TEXT("Use a C++ type such as FCombatDamage."));
		for (const auto& Item : Fields)
		{
			At = Item.Name.Start;
			const FString Name = Item.Name.Value(Source);
			if (!IsIdentifier(Name) || Name == Cpp || Name == TEXT("StaticStruct") || FName(*Name).IsNone() || Proposed.Contains(FName(*Name)))
				return Fail(TEXT("Invalid or duplicate field: ") + Name);
			FClingStructField Value;
			if (const auto* Original = Asset.Fields.FindByPredicate([&](const auto& Old) { return Old.Name == Name; }))
				Value = *Original;
			Value.Name = Name;
			Value.bArray = Item.bArray;
			Value.Type = EClingStructField::ScriptStruct;
			for (int32 I = 0; I < static_cast<int32>(EClingStructField::ScriptStruct); ++I)
			{
				FClingStructField Probe;
				Probe.Type = static_cast<EClingStructField>(I);
				FString TypeName;
				FieldDeclaration(Probe, TypeName);
				if (Item.Element == TypeName)
				{
					Value.Type = Probe.Type;
					break;
				}
			}
			if (Value.Type == EClingStructField::ScriptStruct)
			{
				if (Item.Element == Cpp) return Fail(TEXT("A struct cannot contain itself."));
				FString Reason;
				if (!ResolveNested(Item.Element, Value.Struct, Reason)) return Fail(Reason);
				if (Value.Struct.ToSoftObjectPath() == FSoftObjectPath(&Asset)) return Fail(TEXT("A struct cannot contain itself."));
			}
			else Value.Struct.Reset();

			const FString Literal = Item.Initializer.Value(Source);
			if (!Value.bArray && (Value.Type == EClingStructField::Int32 || Value.Type == EClingStructField::String))
			{
				FClingScriptDefault Parsed;
				if (Item.bDefault && !Parsed.Parse(Item.Element, Literal))
					return Fail(TEXT("Expected a literal for ") + Name);
				if (Value.Type == EClingStructField::Int32) Value.InitialInteger = static_cast<int32>(Parsed.Number[0]);
				else Value.InitialString = MoveTemp(Parsed.String);
			}
			else
			{
				// The original definition stores only int32 and FString defaults.
				// For every other kind require the actual exported initializer.
				FString Element = Item.Element;
				FString Canonical = FieldDeclaration(Value, Element);
				FString ParseError;
				FReader Single(Canonical, ParseError);
				FFieldRange Expected;
				if (!Single.ReadField(Expected) || (Item.bDefault && (!Expected.bDefault || Expected.Initializer.Value(Canonical) != Literal)))
					return Fail(TEXT("Keep the exported initializer for ") + Name + TEXT(". Editable defaults are int32 and FString."));
			}
			Proposed.Add(FName(*Name), Item.DeclaredType());
			Values.Add(MoveTemp(Value));
		}
		return true;
	}
};

// Reconcile the Details array with the last source view. Match whole fields by
// name on reorders, then replace only changed token ranges in the original.
static FString ProjectField(const FString& Old, const FFieldRange& Before, const FString& New, const FFieldRange& After)
{
	const int32 Base = Before.Whole.Start;
	FString Result = Before.Whole.Value(Old);
	auto Patch = [&](FRange Range, const FString& Value)
	{
		Result = Result.Left(Range.Start - Base) + Value + Result.Mid(Range.End - Base);
	};
	if (Before.bDefault && After.bDefault)
	{
		const FString Original = Before.Initializer.Value(Old);
		const FString NewLiteral = After.Initializer.Value(New);
		FClingScriptDefault A, B;
		if (Before.Element != After.Element || !A.Parse(Before.Element, Original) || !B.Parse(After.Element, NewLiteral) ||
			A.Literal(Before.Element) != B.Literal(After.Element))
			Patch(Before.Initializer, NewLiteral);
	}
	else if (Before.bDefault)
	{
		FClingScriptDefault Parsed;
		const bool bEmptyString = Before.DeclaredType() == TEXT("FString") && After.DeclaredType() == TEXT("FString") &&
			Parsed.Parse(Before.Element, Before.Initializer.Value(Old)) && Parsed.String.IsEmpty();
		if (!bEmptyString)
		{
			FString Unused;
			FReader Position(Old, Unused);
			Position.At = Before.Name.End;
			Position.Skip();
			Patch({Position.At, Before.Initializer.End}, FString());
		}
	}
	else if (After.bDefault && (Before.DeclaredType() != After.DeclaredType() ||
		(After.Element == TEXT("int32") && After.Initializer.Value(New) != TEXT("0")) || After.Element == TEXT("FString")))
		Patch({Before.Name.End, Before.Name.End}, TEXT(" = ") + After.Initializer.Value(New));

	if (Before.Name.Value(Old) != After.Name.Value(New)) Patch(Before.Name, After.Name.Value(New));
	if (Before.DeclaredType() != After.DeclaredType()) Patch(Before.Type, After.Type.Value(New));
	return Result;
}
}

FString ClingScriptStructPrivate::DisplayType(const FClingStructField& Field)
{
	FString Element;
	if (Field.Type == EClingStructField::ScriptStruct)
	{
		// A collapsed Details row must not synchronously load an asset.
		if (const auto* Child = Field.Struct.Get()) Element = ClingStructText::TypeName(*Child);
		else if (!Field.Struct.IsNull())
		{
			auto& Registry = FModuleManager::GetModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
			const auto Data = Registry.GetAssetByObjectPath(Field.Struct.ToSoftObjectPath());
			Data.GetTagValue(GET_MEMBER_NAME_CHECKED(UClingScriptStruct, CppType), Element);
			if (Data.IsValid() && Element.IsEmpty()) Element = SuggestedType(Data.PackageName.ToString());
		}
		if (Element.IsEmpty()) Element = TEXT("?");
	}
	FieldDeclaration(Field, Element);
	return Element;
}

bool FClingStructDocument::Read(const UClingScriptStruct& Asset, FString& Text, FString& Error)
{
	using namespace ClingStructText;
	Error.Reset();
	if (Asset.bHasDeclarationDraft)
	{
		Text = Asset.DeclarationDraft;
		return true;
	}
	const FString Type = TypeName(Asset);
	const FString& Original = Asset.Declaration;
	FReader Previous(Original, Error);
	const bool bSaved = !Original.IsEmpty();
	if (bSaved && !Previous.Parse()) return false;
	Text = bSaved ? Original.Left(Previous.Type.Start) + Type + Original.Mid(Previous.Type.End, Previous.FirstField - Previous.Type.End)
		: TEXT("USTRUCT(BlueprintType)\nstruct ") + Type + TEXT("\n{\n    GENERATED_BODY()\n");
	TSet<FString> Names;
	for (const auto& Field : Asset.Fields) Names.Add(Field.Name);
	TSet<int32> Used;
	for (int32 Index = 0; Index < Asset.Fields.Num(); ++Index)
	{
		const auto& Field = Asset.Fields[Index];
		FString Element;
		if (Field.Type == EClingStructField::ScriptStruct)
		{
			const auto* Child = Field.Struct.LoadSynchronous();
			if (!Child)
			{
				Error = TEXT("Choose a Script Struct for ") + Field.Name + TEXT(" before opening the source.");
				return false;
			}
			Element = TypeName(*Child);
		}
		const FString Canonical = FieldDeclaration(Field, Element);
		int32 I = Previous.Fields.IndexOfByPredicate([&](const auto& F) { return F.Name.Value(Original) == Field.Name; });
		if (I == INDEX_NONE && Previous.Fields.IsValidIndex(Index) && !Names.Contains(Previous.Fields[Index].Name.Value(Original)))
			I = Index;
		if (I != INDEX_NONE && !Used.Contains(I))
		{
			FReader Single(Canonical, Error);
			FFieldRange New;
			if (!Single.ReadField(New)) return false;
			Text += ProjectField(Original, Previous.Fields[I], Canonical, New);
			Used.Add(I);
		}
		else Text += TEXT("\n") + Canonical.TrimEnd();
	}
	Text += bSaved ? Original.Mid(Previous.Tail) : FString(TEXT("\n};\n"));
	return true;
}

bool FClingStructDocument::HasDraft(const UClingScriptStruct& Asset)
{
	return Asset.bHasDeclarationDraft;
}

void FClingStructDocument::Edit(UClingScriptStruct& Asset, const FString& Text)
{
	if (Asset.bHasDeclarationDraft && Asset.DeclarationDraft == Text) return;
	Asset.Modify();
	Asset.bHasDeclarationDraft = true;
	Asset.DeclarationDraft = Text;
}

void FClingStructDocument::Discard(UClingScriptStruct& Asset)
{
	if (!Asset.bHasDeclarationDraft) return;
	Asset.Modify();
	Asset.bHasDeclarationDraft = false;
	Asset.DeclarationDraft.Reset();
}

bool FClingStructDocument::Apply(UClingScriptStruct& Asset, FString& Error)
{
	using namespace ClingStructText;
	Error.Reset();
	if (!Asset.bHasDeclarationDraft) return true;
	FReader Reader(Asset.DeclarationDraft, Error);
	TArray<FClingStructField> Values;
	TMap<FName, FString> Proposed;
	if (!Reader.Parse() || !Reader.Decode(Asset, Values, Proposed)) return false;
	const FString Type = Reader.Type.Value(Asset.DeclarationDraft);
	if (!Asset.ValidateDeclaration(Type, Proposed, Error)) return false;
	FScopedTransaction EditFields(INVTEXT("Apply Script Struct text"));
	Asset.Modify();
	if (TypeName(Asset) != Type) Asset.CppType = Type;
	Asset.Fields = MoveTemp(Values);
	Asset.Declaration = MoveTemp(Asset.DeclarationDraft);
	Asset.bHasDeclarationDraft = false;
	return true;
}
