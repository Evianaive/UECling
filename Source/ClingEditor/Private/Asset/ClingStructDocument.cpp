#include "Asset/ClingStructDocument.h"

#include "Asset/ClingMethodDeclarationReader.h"
#include "Asset/ClingScriptIncludes.h"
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

static bool ResolveNested(const FString& Type, TSoftObjectPtr<UClingScriptStruct>& Out, FString& Error, bool* bMissing = nullptr)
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
		if (bMissing) *bMissing = Matches.IsEmpty();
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
	FRange Whole, PropertyMacro, Type, Name, Initializer;
	int32 AfterInitializer = 0;
	FString Element;
	bool bArray = false;
	bool bDefault = false;

	FString DeclaredType() const { return bArray ? TEXT("TArray<") + Element + TEXT(">") : Element; }
};

// A missing initializer uses the same value as a new field in Details.
// Recognize previously exported constants without executing C++ in the editor.
static bool ParseLiteral(const FString& Type, const FString& Text, FClingScriptDefault& Out)
{
	Out = {};
	if (Text.IsEmpty()) return true;
	if (Type == TEXT("int64") && Text == TEXT("MIN_int64"))
	{
		Out.Integer = MIN_int64;
		return true;
	}
	if (!Out.Parse(Type, Text)) return false;
	if (Type == TEXT("FName") && Out.String.Equals(TEXT("None"), ESearchCase::IgnoreCase)) Out.String.Reset();
	return true;
}

struct FReader : FClingMethodDeclarationReader
{
	using FClingMethodDeclarationReader::FClingMethodDeclarationReader;
	FRange Type, Parent;
	int32 FirstField = 0;
	int32 Tail = 0;
	TArray<FFieldRange> Fields;
	TArray<FString> Includes;
	TArray<FClingScriptDocument::FMember> Methods;
	TSet<FName> MethodNames;
	TSet<FName> ReflectedNames;
	TMap<FString, TSoftObjectPtr<UClingScriptStruct>> SignatureTypes;

	bool ResolveMethodType(const FString& Spelling, FString& Reason)
	{
		// Distinguish signature references from by-value data dependencies.
		// A script receiver can return itself. Peers are also available on
		// the very first compile, without a stale registered class or struct.
		FString Element = Spelling, Key;
		if (Spelling.StartsWith(TEXT("TArray<"), ESearchCase::CaseSensitive) && Spelling.EndsWith(TEXT(">")))
			Element = Spelling.Mid(7, Spelling.Len() - 8);
		else if (Spelling.StartsWith(TEXT("TMap<"), ESearchCase::CaseSensitive) && Spelling.EndsWith(TEXT(">")))
		{
			if (!Spelling.Mid(5, Spelling.Len() - 6).Split(TEXT(", "), &Key, &Element))
			{
				Reason = TEXT("TMap requires a key and a value type.");
				return false;
			}
		}
		FEdGraphPinType Pin;
		if (Element.StartsWith(TEXT("F"), ESearchCase::CaseSensitive) && IsIdentifier(Element))
		{
			bool bKnown = Element == Type.Value(Source) || SignatureTypes.Contains(Element);
			if (!bKnown)
			{
				TSoftObjectPtr<UClingScriptStruct> Target;
				bool bMissing = false;
				FString Issue;
				if (ResolveNested(Element, Target, Issue, &bMissing))
				{
					SignatureTypes.Add(Element, Target);
					bKnown = true;
				}
				else if (!bMissing)
				{
					Reason = MoveTemp(Issue);
					return false;
				}
			}
			// Keep K2's key validation, including its hashability check, when
			// only the value type is waiting for UHT.
			if (bKnown) return Key.IsEmpty() ||
				ClingScriptMethodEditor::MakeMethodPin(TEXT("TMap<") + Key + TEXT(", int32>"), Pin, Reason);
		}
		return ClingScriptMethodEditor::MakeMethodPin(Spelling, Pin, Reason);
	}

	bool ReadMethod(int32 Start)
	{
		FClingScriptDocument::FMember Member;
		Member.Begin = Start;
		Member.DeclarationOffset = At;
		if (Accept(TEXT("UFUNCTION")))
		{
			if (!ReadSignature(Member)) return false;
			if (Member.bPure && !Member.bConst) return Fail(TEXT("A BlueprintPure struct method must be const."));
			if (Member.bCallInEditor || Member.bExec)
				return Fail(TEXT("A Script Struct method cannot be an Exec or CallInEditor command."));
			if (Member.Parameters.Num() + (Member.HasReturn() ? 1 : 0) + 1 > MAX_uint8)
				return Fail(TEXT("The struct input and method signature exceed UFunction::NumParms."));
			if (MethodNames.Contains(FName(*Member.Name)))
				return Fail(TEXT("Blueprint methods cannot be overloaded: ") + Member.Name);
			ReflectedNames.Add(FName(*Member.Name));
		}
		else
		{
			if (!ReadCppSignature(Member)) return false;
			if (ReflectedNames.Contains(FName(*Member.Name)))
				return Fail(TEXT("Blueprint methods cannot be overloaded: ") + Member.Name);
		}
		if (!IsIdentifier(Member.Name) || Member.Name == Type.Value(Source) ||
			Member.Name == TEXT("StaticStruct") || Member.Name == TEXT("Super"))
			return Fail(TEXT("Invalid or reserved Script Struct method: ") + Member.Name);
		if (!Expect(TEXT("{")) || !ScanUntil('}') || !Expect(TEXT("}"))) return false;
		Member.End = At;
		MethodNames.Add(FName(*Member.Name));
		Methods.Add(MoveTemp(Member));
		return true;
	}

	bool ReadField(FFieldRange& Field)
	{
		Field.Whole.Start = At;
		Skip();
		Field.PropertyMacro.Start = At;
		FClingPropertySpecifiers Options;
		if (!Expect(TEXT("UPROPERTY")) || !Options.Read(*this, FClingPropertySpecifiers::EOwner::ScriptStruct)) return false;
		Field.PropertyMacro.End = At;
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
		if (!FClingPropertySpecifiers::ReadInitializer(*this, Field.bDefault, Field.Initializer.Start, Field.Initializer.End)) return false;
		Field.AfterInitializer = Peek(-1) == '}' ? At : Field.Initializer.End;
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
		while (Accept(TEXT("#")))
		{
			if (!Expect(TEXT("include")) || !Expect(TEXT("\""))) return false;
			const int32 Start = At;
			while (Peek() && Peek() != '"' && Peek() != '\n' && Peek() != '\r') ++At;
			const FString Include = Source.Mid(Start, At - Start);
			if (Peek() != '"' || !Include.EndsWith(TEXT(".h")) || Include.EndsWith(TEXT(".generated.h")) ||
				Include.Contains(TEXT("..")) || Include.Contains(TEXT("\\")) || Include.Contains(TEXT(":")) ||
				!FPaths::IsRelative(Include)) return Fail(TEXT("Use a relative public .h include. UECling manages the generated header."));
			++At;
			if (Include != TEXT("CoreMinimal.h")) Includes.AddUnique(Include);
		}
		if (!Expect(TEXT("USTRUCT")) || !Expect(TEXT("(")) || !Expect(TEXT("BlueprintType")) || !Expect(TEXT(")")) ||
			!Expect(TEXT("struct"))) return false;
		Skip();
		Type.Start = At;
		Identifier();
		Type.End = At;
		TypeResolver = [this](const FString& Spelling, FString& Reason) { return ResolveMethodType(Spelling, Reason); };
		if (Accept(TEXT(":")))
		{
			if (!Expect(TEXT("public"))) return false;
			Skip();
			Parent.Start = At;
			if (Identifier().IsEmpty()) return Fail(TEXT("Expected a public USTRUCT base type."));
			Parent.End = At;
			if (Accept(TEXT(","))) return Fail(TEXT("A Script Struct has a single reflected base."));
		}
		if (!Expect(TEXT("{")) || !Expect(TEXT("GENERATED_BODY")) || !Expect(TEXT("(")) || !Expect(TEXT(")"))) return false;
		FirstField = At;
		for (;;)
		{
			Tail = At;
			Skip();
			if (Peek() == '}') break;
			const int32 Start = At;
			if (!Accept(TEXT("UPROPERTY")))
			{
				At = Start;
				if (!ReadMethod(Tail)) return false;
				continue;
			}
			At = Tail;
			if (!ReadField(Fields.AddDefaulted_GetRef())) return false;
		}
		++At;
		if (!Expect(TEXT(";"))) return false;
		Skip();
		if (At != Source.Len()) return Fail(TEXT("Expected the end of the structure."));
		return Error.IsEmpty();
	}

	bool Decode(const UClingScriptStruct& Asset, FClingStructParent& Base, TArray<FClingStructField>& Values, TMap<FName, FString>& Proposed)
	{
		const FString Cpp = Type.Value(Source);
		if (!IsIdentifier(Cpp) || Cpp.Len() < 2 || Cpp[0] != 'F' || !FChar::IsUpper(Cpp[1]))
			return Fail(TEXT("Use a C++ type such as FCombatDamage."));
		if (Parent.End)
		{
			At = Parent.Start;
			const FString Name = Parent.Value(Source);
			if (Name == Cpp) return Fail(TEXT("A struct cannot inherit from itself."));
			bool bMissing = false;
			FString Reason;
			if (ResolveNested(Name, Base.Script, Reason, &bMissing)) Base.Kind = EClingStructParent::ScriptStruct;
			else if (!bMissing) return Fail(Reason);
			else
			{
				Base.Kind = EClingStructParent::NativeStruct;
				Base.NativeType = Name;
			}
		}
		for (const auto& Item : Fields)
		{
			At = Item.Name.Start;
			const FString Name = Item.Name.Value(Source);
			if (!IsIdentifier(Name) || MethodNames.Contains(FName(*Name)) || Name == TEXT("Super"))
				return Fail(TEXT("Field name conflicts with a method or generated member: ") + Name);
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
			if (Value.bArray || Value.Type == EClingStructField::ScriptStruct)
			{
				if (!Literal.IsEmpty()) return Fail(TEXT("Arrays and nested structures use their native defaults: ") + Name);
			}
			else
			{
				FClingScriptDefault Parsed;
				if (!ParseLiteral(Item.Element, Literal, Parsed))
					return Fail(TEXT("Expected a ") + Item.Element + TEXT(" literal for ") + Name);
				const double* N = Parsed.Number;
				switch (Value.Type)
				{
				case EClingStructField::Int32: Value.InitialInteger = static_cast<int32>(N[0]); break;
				case EClingStructField::Int64: Value.InitialInt64 = Parsed.Integer; break;
				case EClingStructField::Float: Value.InitialFloat = static_cast<float>(N[0]); break;
				case EClingStructField::Double: Value.InitialDouble = N[0]; break;
				case EClingStructField::Bool: Value.bInitialBool = N[0] != 0.; break;
				case EClingStructField::String: Value.InitialString = MoveTemp(Parsed.String); break;
				case EClingStructField::Name: Value.InitialName = FName(*Parsed.String); break;
				case EClingStructField::Text: Value.InitialText = MoveTemp(Parsed.String); break;
				case EClingStructField::Vector: Value.InitialVector = FVector(N[0], N[1], N[2]); break;
				case EClingStructField::Rotator: Value.InitialRotator = FRotator(N[0], N[1], N[2]); break;
				case EClingStructField::LinearColor: Value.InitialColor = FLinearColor(float(N[0]), float(N[1]), float(N[2]), float(N[3])); break;
				default: return Fail(TEXT("Unsupported default type: ") + Item.Element);
				}
			}
			Proposed.Add(FName(*Name), Item.DeclaredType());
			Values.Add(MoveTemp(Value));
		}
		return true;
	}
};

// Both the text view and UHT mirror must associate the same macro with a
// Details edit. Prefer names on reorder, then the old slot on a rename.
static TArray<int32> MatchFields(const UClingScriptStruct& Asset, const FReader& Previous)
{
	TSet<FString> Names;
	for (const auto& Field : Asset.Fields) Names.Add(Field.Name);
	TMap<FString, int32> ByName;
	for (int32 I = 0; I < Previous.Fields.Num(); ++I)
		ByName.Add(Previous.Fields[I].Name.Value(Previous.Source), I);
	TArray<int32> Matches;
	for (int32 Index = 0; Index < Asset.Fields.Num(); ++Index)
	{
		int32 Slot = INDEX_NONE;
		if (!ByName.RemoveAndCopyValue(Asset.Fields[Index].Name, Slot) && Previous.Fields.IsValidIndex(Index) &&
			!Names.Contains(Previous.Fields[Index].Name.Value(Previous.Source))) Slot = Index;
		Matches.Add(Slot);
	}
	return Matches;
}

// Replace only changed token ranges in the original.
static FString ProjectField(const FString& Old, const FFieldRange& Before, const FString& New, const FFieldRange& After)
{
	const int32 Base = Before.Whole.Start;
	FString Result = Before.Whole.Value(Old);
	auto Patch = [&](FRange Range, const FString& Value)
	{
		Result = Result.Left(Range.Start - Base) + Value + Result.Mid(Range.End - Base);
	};
	auto SameValue = [&]()
	{
		if (Before.DeclaredType() != After.DeclaredType()) return false;
		FClingScriptDefault A, B;
		return ParseLiteral(Before.Element, Before.Initializer.Value(Old), A) &&
			ParseLiteral(After.Element, After.Initializer.Value(New), B) &&
			A.Literal(Before.Element).Equals(B.Literal(After.Element), ESearchCase::CaseSensitive);
	};
	if ((Before.bDefault || After.bDefault) && !SameValue())
	{
		if (Before.bDefault && After.bDefault)
			Patch(Before.Initializer, After.Initializer.Value(New));
		else if (Before.bDefault)
		{
			FString Unused;
			FReader Position(Old, Unused);
			Position.At = Before.Name.End;
			Position.Skip();
			Patch({Position.At, Before.AfterInitializer}, FString());
		}
		else Patch({Before.Name.End, Before.Name.End}, TEXT(" = ") + After.Initializer.Value(New));
	}

	if (Before.Name.Value(Old) != After.Name.Value(New)) Patch(Before.Name, After.Name.Value(New));
	if (Before.DeclaredType() != After.DeclaredType()) Patch(Before.Type, After.Type.Value(New));
	return Result;
}
}

bool ClingScriptStructPrivate::ResolveParent(const FClingStructParent& Base, FResolvedParent& Result, FString& Error)
{
	Result = {};
	if (Base.Kind == EClingStructParent::None) return true;
	if (Base.Kind == EClingStructParent::ScriptStruct)
	{
		Result.Script = Base.Script.LoadSynchronous();
		if (!Result.Script)
		{
			Error = TEXT("Choose a Script Struct base or select None.");
			return false;
		}
		Result.Type = ClingStructText::TypeName(*Result.Script);
		Result.Include = Result.Script->GetPackage()->GetName().Mid(1) + TEXT(".h");
		Result.Identity = Result.Script->GetDefinitionId().ToString(EGuidFormats::Digits) + TEXT("/") + Result.Type;
		return true;
	}
	Result.Type = Base.NativeType;
	Result.Include = ClingTypedScriptAssets::FindPublicTypeHeader(Result.Type);
	if (Base.Kind != EClingStructParent::NativeStruct || !IsIdentifier(Result.Type) || Result.Include.IsEmpty())
	{
		Error = TEXT("Expected a unique public USTRUCT from the Editor target, such as FTableRowBase. Got ") + Result.Type;
		return false;
	}
	for (TObjectIterator<UScriptStruct> It; It; ++It)
	{
		if (!(It->StructFlags & STRUCT_Native) || It->HasAnyFlags(RF_NewerVersionExists) ||
			!It->GetStructCPPName().Equals(Result.Type, ESearchCase::CaseSensitive) || !It->GetCppStructOps()) continue;
		if (Result.Native)
		{
			Error = TEXT("Ambiguous native USTRUCT base ") + Result.Type;
			return false;
		}
		Result.Native = *It;
	}
	if (!Result.Native)
	{
		Error = TEXT("Expected a loaded, reflected native USTRUCT base. Got ") + Result.Type;
		return false;
	}
	Result.Identity = Result.Native->GetPathName();
	return true;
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
	FResolvedParent Base;
	if (!ResolveParent(Asset.ParentStruct, Base, Error)) return false;
	Text = (bSaved ? Original.Left(Previous.Type.Start) : FString(TEXT("USTRUCT(BlueprintType)\nstruct "))) + Type;
	int32 Rest = Previous.Type.End;
	if (Previous.Parent.End)
	{
		if (!Base.Type.IsEmpty())
			Text += Original.Mid(Rest, Previous.Parent.Start - Rest) + Base.Type;
		Rest = Previous.Parent.End;
	}
	else if (!Base.Type.IsEmpty()) Text += TEXT(" : public ") + Base.Type;
	Text += bSaved ? Original.Mid(Rest, Previous.FirstField - Rest) : FString(TEXT("\n{\n    GENERATED_BODY()\n"));
	// Reconcile only the old field slots. Method bodies and their comments
	// between slots stay in the document even when fields move or disappear.
	int32 Cursor = Previous.FirstField;
	const TArray<int32> Matches = MatchFields(Asset, Previous);
	for (int32 Index = 0; Index < Asset.Fields.Num(); ++Index)
	{
		if (Previous.Fields.IsValidIndex(Index))
		{
			const auto& Slot = Previous.Fields[Index].Whole;
			Text += Original.Mid(Cursor, Slot.Start - Cursor);
			Cursor = Slot.End;
		}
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
		const int32 I = Matches[Index];
		if (I != INDEX_NONE)
		{
			FReader Single(Canonical, Error);
			FFieldRange New;
			if (!Single.ReadField(New)) return false;
			Text += ProjectField(Original, Previous.Fields[I], Canonical, New);
		}
		else Text += TEXT("\n") + Canonical.TrimEnd();
	}
	for (int32 I = Asset.Fields.Num(); I < Previous.Fields.Num(); ++I)
	{
		const auto& Slot = Previous.Fields[I].Whole;
		Text += Original.Mid(Cursor, Slot.Start - Cursor);
		Cursor = Slot.End;
	}
	Text += bSaved ? Original.Mid(Cursor) : FString(TEXT("\n};\n"));
	return true;
}

// UHT owns the real static UFunction and its exec thunk. The struct member
// stays a normal C++ call, including for other scripts that include this type.
static FString MakeStructFunction(const FString& Type, FClingMethodSignature Method)
{
	const FString Name = Method.Name;
	FString Target = TEXT("Target");
	while (Method.Parameters.ContainsByPredicate([&](const auto& P) { return Target.Equals(P.Name, ESearchCase::IgnoreCase); }))
		Target += TEXT("Struct");
	TArray<FString> Args;
	for (const auto& P : Method.Parameters) Args.Add(P.Name);
	FClingMethodParameter Receiver;
	Receiver.Name = Target;
	Receiver.Type = Type;
	Receiver.Mode = Method.bConst ? EClingParameterMode::ConstReference : EClingParameterMode::InOut;
	Method.Parameters.Insert(MoveTemp(Receiver), 0);
	Method.Name = Type + TEXT("_") + Name;
	Method.bConst = false;
	if (Method.Category.IsEmpty()) Method.Category = TEXT("Script|") + Type.Mid(1);
	if (!Method.FindMeta(TEXT("ScriptMethod"))) Method.Metadata.Add({TEXT("ScriptMethod"), Name, false});
	if (!Method.FindMeta(TEXT("DisplayName")))
		Method.Metadata.Add({TEXT("DisplayName"), FName::NameToDisplayString(Name, false) + TEXT(" (") + Type.Mid(1) + TEXT(")"), false});
	// Numeric AdvancedDisplay counts leading pins. Keep the authored pins
	// in the same groups after inserting the struct receiver.
	for (auto& Entry : Method.Metadata)
		if (Entry.Key.Equals(TEXT("AdvancedDisplay"), ESearchCase::IgnoreCase) && Entry.Value.IsNumeric())
		{
			int32 Count = 0;
			if (LexTryParseString(Count, *Entry.Value) && Count >= 0 && Count < MAX_int32)
				Entry.Value = LexToString(Count + 1);
		}
	return TEXT("    ") + Method.FunctionMacro(true, TEXT("    ")) + TEXT("\n    static ") + Method.Declaration()
		+ TEXT("\n    {\n        ") + (Method.HasReturn() ? TEXT("return ") : TEXT("")) + Target + TEXT(".") + Name
		+ TEXT("(") + FString::Join(Args, TEXT(", ")) + TEXT(");\n    }\n");
}

bool FClingStructDocument::ExportDeclaration(const UClingScriptStruct& Asset, const FString& Type, FExport& Out, FString& Error)
{
	if (Asset.Declaration.IsEmpty()) return true;
	ClingStructText::FReader Reader(Asset.Declaration, Error);
	if (!Reader.Parse()) return false;
	Out.Includes = MoveTemp(Reader.Includes);
	Out.Names = MoveTemp(Reader.MethodNames);
	Out.SignatureTypes = MoveTemp(Reader.SignatureTypes);
	const TArray<int32> Matches = ClingStructText::MatchFields(Asset, Reader);
	for (int32 Index = 0; Index < Matches.Num(); ++Index)
	{
		if (Matches[Index] != INDEX_NONE)
			Out.PropertyMacros.Add(FName(*Asset.Fields[Index].Name), Reader.Fields[Matches[Index]].PropertyMacro.Value(Asset.Declaration));
	}
	for (const auto& Method : Reader.Methods)
	{
		const FString& Source = Asset.Declaration;
		FClingMethodSignature Definition = Method;
		if (Method.IsCppOnly())
		{
			// Keep templates, constexpr, deduced return types and other
			// declarations requiring definition visibility in the header.
			FString Why;
			FClingCppMethodReader Parser(Method.CppSignature, Why);
			if (Reader.ReflectedNames.IsEmpty() || Method.CppSignature.Contains(TEXT("noexcept")) ||
				!Parser.Read(Definition, Reader.Imports))
			{
				Out.Declarations += Source.Mid(Method.Begin, Method.End - Method.Begin) + TEXT("\n");
				continue;
			}
			Definition.CppSignature.Reset();
			Out.Declarations += TEXT("\n    ") + Method.CppSignature + TEXT(";\n");
		}
		else
		{
			Out.Declarations += TEXT("\n    ") + Method.Declaration(true) + TEXT(";\n");
			Out.Wrappers += MakeStructFunction(Type, Method);
		}
		// Body-only edits change this struct's translation unit. Keep the UHT
		// inputs, Blueprint signature, and full registration key unchanged.
		Definition.Name = Type + TEXT("::") + Method.Name;
		for (auto& P : Definition.Parameters) P.Default.Reset();
		Out.Definitions += TEXT("\n") + Source.Mid(Method.Begin, Method.DeclarationOffset - Method.Begin).TrimStart()
			+ Definition.Declaration(true) + Source.Mid(Method.SignatureEnd, Method.End - Method.SignatureEnd) + TEXT("\n");
	}
	return true;
}

bool FClingStructDocument::ListMethods(const FString& Text, TArray<FLocation>& Entries, FString& Error)
{
	Entries.Reset();
	Error.Reset();
	ClingStructText::FReader Reader(Text, Error);
	if (!Reader.Parse()) return false;
	for (const auto& Method : Reader.Methods)
	{
		const auto Kind = Method.IsCppOnly() ? EClingStructMethod::Cpp :
			Method.bPure ? EClingStructMethod::Pure : EClingStructMethod::Callable;
		Entries.Add({Kind, Method.Declaration(true), Reader.Line(Method.SignatureBegin) - 1});
	}
	return true;
}

bool FClingStructDocument::AppendMethod(FString& Text, EClingStructMethod Kind, int32& Line, FString& Error)
{
	Error.Reset();
	ClingStructText::FReader Reader(Text, Error);
	if (!Reader.Parse()) return false;
	TSet<FName> Taken = MoveTemp(Reader.MethodNames);
	Taken.Add(FName(*Reader.Type.Value(Text)));
	for (const auto& Field : Reader.Fields) Taken.Add(FName(*Field.Name.Value(Text)));
	const FString Stem = Kind == EClingStructMethod::Cpp ? TEXT("Helper") :
		Kind == EClingStructMethod::Pure ? TEXT("Query") : TEXT("Apply");
	FString Name = Stem;
	for (int32 I = 2; Taken.Contains(FName(*Name)); ++I) Name = Stem + FString::FromInt(I);
	FString Addition = TEXT("\n\n    ");
	if (Kind == EClingStructMethod::Pure)
		Addition += TEXT("UFUNCTION(BlueprintPure)\n    bool ") + Name + TEXT("() const\n    {\n        return false;\n    }");
	else
	{
		if (Kind == EClingStructMethod::Callable) Addition += TEXT("UFUNCTION(BlueprintCallable)\n    ");
		Addition += TEXT("void ") + Name + TEXT("()\n    {\n        \n    }");
	}
	Line = Reader.Line(Reader.Tail) - 1 + (Kind == EClingStructMethod::Cpp ? 2 : 3);
	Text.InsertAt(Reader.Tail, Addition);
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
	FClingStructParent Parent;
	TMap<FName, FString> Proposed;
	if (!Reader.Parse() || !Reader.Decode(Asset, Parent, Values, Proposed)) return false;
	const FString Type = Reader.Type.Value(Asset.DeclarationDraft);
	if (!Asset.ValidateDeclaration(Type, Parent, Proposed, Error)) return false;
	FScopedTransaction EditFields(INVTEXT("Apply Script Struct text"));
	Asset.Modify();
	if (TypeName(Asset) != Type) Asset.CppType = Type;
	Asset.ParentStruct = MoveTemp(Parent);
	Asset.Fields = MoveTemp(Values);
	Asset.Declaration = MoveTemp(Asset.DeclarationDraft);
	Asset.bHasDeclarationDraft = false;
	return true;
}
