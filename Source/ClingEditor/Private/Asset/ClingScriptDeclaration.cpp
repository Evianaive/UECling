#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptClassFilter.h"
#include "Asset/ClingScriptDeclarationReader.h"
#include "Asset/ClingScriptInstanceState.h"
#include "Asset/ClingMethodDeclarationReader.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDefaults.h"
#include "ClingScriptBlueprint.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "GameFramework/Actor.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/Kismet2NameValidators.h"
#include "Misc/PackageName.h"

FString FClingScriptDocument::BaseName(const UClass* Parent)
{
	if (!Parent) return TEXT("UObject");
	// The script spelling follows its public API, never the transient skeleton
	// or the Blueprint asset's generated _C suffix.
	const auto* BP = UClingScriptBlueprintFactory::InlineParent(Parent);
	const FString Type = FString(Parent->GetPrefixCPP()) + (BP ? BP->GetName() : Parent->GetName());
	return BP && !ClingScriptMethodEditor::IsMemberName(Type) ? FString(Parent->GetPrefixCPP()) + TEXT("ScriptBase") : Type;
}

namespace ClingScriptDeclaration
{
static FString ParentName(const UClingScriptBlueprint& Asset)
{
	return FClingScriptDocument::BaseName(Asset.ParentClass);
}

// A logical class name independent of the package path. Renaming the asset
// must not invalidate a saved draft or require rewriting a user's comments.
static FString ClassName(const UClingScriptBlueprint& Asset)
{
	const FString Prefix = ParentName(Asset).Left(1);
	const FString Name = Prefix + Asset.GetName();
	return ClingScriptMethodEditor::IsMemberName(Name) && !Asset.ConflictsWithNativeClassName() ?
		Name : Prefix + TEXT("Script");
}

static FString FieldType(const FBPVariableDescription& Variable)
{
	for (const FString& Type : ClingScriptMethodEditor::FieldPresets())
	{
		FEdGraphPinType Pin;
		FString Reason;
		if (ClingScriptMethodEditor::MakeFieldPin(Type, Pin, Reason) && Variable.VarType == Pin) return Type;
	}
	return {};
}

static FString MethodText(const FString& Signature, const FString& Body)
{
	return FString::Printf(TEXT("\tUFUNCTION(BlueprintCallable)\n\t%s\n\t{\n%s\n\t}\n"), *Signature, *Body);
}

static FString FieldText(const FString& Type, const FString& Name, const FString& Initializer)
{
	return FString::Printf(TEXT("\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\t%s %s%s;\n"), *Type, *Name,
		Initializer.IsEmpty() ? TEXT("") : *(TEXT(" = ") + Initializer));
}

struct FReader : FClingMethodDeclarationReader
{
	using FClingMethodDeclarationReader::FClingMethodDeclarationReader;
	FClingScriptClassFilter ClassFilters;

	bool ReadClassOptions(const UClingScriptBlueprint& Asset, FClingScriptDocument& Doc)
	{
		if (!Expect(TEXT("("))) return false;
		if (Accept(TEXT(")"))) return true;
		TSet<FString> Seen;
		do
		{
			const FString Key = Identifier();
			if (Key.IsEmpty() || Seen.Contains(Key)) return Fail(TEXT("Missing or duplicate UCLASS specifier: ") + Key);
			Seen.Add(Key);
			if (Key == TEXT("Abstract")) Doc.bAbstract = true;
			else if (Key == TEXT("Blueprintable")) Doc.bBlueprintable = true;
			else if (Key == TEXT("BlueprintType")) continue; // Kismet normal Blueprints already supply this.
			else if (Key == TEXT("Placeable") || Key == TEXT("NotPlaceable"))
			{
				if (!Asset.ParentClass || !Asset.ParentClass->IsChildOf<AActor>())
					return Fail(TEXT("Only Actor scripts support Placeable and NotPlaceable."));
				if (!Doc.Placement.IsNone()) return Fail(TEXT("Placeable and NotPlaceable are mutually exclusive."));
				Doc.Placement = FName(*Key);
			}
			else if (Key == TEXT("meta"))
			{
				TArray<FClingFunctionMeta> Items;
				if (!ReadMetadata(Items)) return false;
				TSet<FString> MetadataKeys;
				for (const auto& Item : Items)
				{
					if (Item.bFlag || MetadataKeys.Contains(Item.Key))
						return Fail(TEXT("Expected a unique UCLASS metadata key and value: ") + Item.Key);
					MetadataKeys.Add(Item.Key);
					if (Item.Key == TEXT("DisplayName")) Doc.DisplayName = Item.Value;
					else if (Item.Key == TEXT("ToolTip")) Doc.ToolTip = Item.Value;
					else return Fail(TEXT("Unsupported UCLASS metadata: ") + Item.Key + TEXT(". Use DisplayName or ToolTip."));
				}
			}
			else return Fail(TEXT("Unsupported UCLASS specifier: ") + Key +
				TEXT(". Use Abstract, Blueprintable, BlueprintType, Placeable, NotPlaceable or meta."));
		} while (Accept(TEXT(",")));
		return Expect(TEXT(")"));
	}

	bool ReadMethod(FClingScriptDocument::FMember& Member, bool bBlueprint, const UClass* Parent)
	{
		if (!(bBlueprint ? ReadSignature(Member) : ReadCppSignature(Member, Parent)) || !Expect(TEXT("{"))) return false;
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

	// Probe just the declaration envelope. A failed probe must leave templates,
	// lambdas and other native method syntax to the existing method reader.
	bool IsDataMember() const
	{
		FString Ignored, Type;
		FClingMethodDeclarationReader R(Source, Ignored);
		R.At = At;
		if (!R.TypeSpelling(Type) || R.Identifier().IsEmpty()) return false;
		R.Skip();
		return R.Peek() == '=' || R.Peek() == ';';
	}

	bool ReadNativeField(FClingScriptDocument::FMember& Member)
	{
		if (!TypeSpelling(Member.Type)) return false;
		// Unreflected storage has no GC token or serialization contract. Only
		// admit value types that cannot hide an owning UObject reference.
		if (!FClingScriptInstanceState::Supports(Member.Type))
			return Fail(TEXT("Unsupported unreflected field. Use UPROPERTY for UObject references and GC-managed data."));
		Member.Name = Identifier();
		Member.bCppField = true;
		Member.Line = Line(At);
		Member.Begin = Member.End = At;
		if (Accept(TEXT("=")))
		{
			Member.bHasInitializer = true;
			Skip();
			Member.Begin = At;
			if (!ScanUntil(';', &Member.End)) return false;
			FClingScriptDefault Default;
			const FString Value = Source.Mid(Member.Begin, Member.End - Member.Begin);
			if (!Default.Parse(Member.Type, Value))
				return Fail(TEXT("Use a supported literal or omit the initializer for ") + Member.Name);
		}
		return Expect(TEXT(";"));
	}

	bool ReadField(FClingScriptDocument& Doc, FClingScriptDocument::FMember& Member, const UClass* Parent)
	{
		if (!Member.Property.Read(*this, FClingPropertySpecifiers::EOwner::ScriptBlueprint)) return false;
		Member.SpecifiersEnd = At;
		if (!TypeSpelling(Member.Type)) return false;
		if (Accept(TEXT("::")))
		{
			const FString NestedType = Identifier();
			if (NestedType.IsEmpty()) return Fail(TEXT("Expected a nested property type after '::'."));
			Member.Type += TEXT("::") + NestedType;
		}
		// The worker also checks sizeof/alignof outside the class body. Keep the
		// authored spelling in the document, and qualify the compiled type.
		if (!Doc.FindDelegate(Member.Type))
		{
			if (const auto* Getter = ClingScriptMethodEditor::FindNativeGetter(Member.Type, Parent))
			{
				if (Member.Property.Flags & FClingPropertySpecifiers::DelegateFlags)
					return Fail(TEXT("A getter is single-cast. Use UPROPERTY() without multicast dispatcher flags."));
				if (!Member.Type.Contains(TEXT("::")))
				{
					const auto* Owner = CastChecked<UClass>(Getter->GetOuter());
					Member.Type = FString(Owner->GetPrefixCPP()) + Owner->GetName() + TEXT("::") + Member.Type;
				}
			}
		}
		auto& Pin = Member.FieldPin;
		if (!FClingScriptDelegate::ReadField(*this, Doc, Member.Type, Member.Property, Pin)) return false;
		Member.Name = Identifier();
		FString FilterError;
		if (!ClassFilters.Resolve(Pin, Member.Property, VisibleClasses, FilterError))
			return Fail(Member.Name + TEXT(": ") + FilterError);
		Member.SignatureBegin = At - Member.Name.Len();
		Member.SignatureEnd = At;
		Member.Line = Line(At);
		if (!FClingPropertySpecifiers::ReadInitializer(*this, Member.bHasInitializer, Member.Begin, Member.End)) return false;
		if (Member.bHasInitializer && Member.Begin != Member.End)
		{
			FClingScriptDefault Initial;
			const FString Literal = Source.Mid(Member.Begin, Member.End - Member.Begin);
			const bool bNull = !Pin.IsContainer() && Literal == TEXT("nullptr") &&
				(Pin.PinCategory == UEdGraphSchema_K2::PC_Object || Pin.PinCategory == UEdGraphSchema_K2::PC_Class);
			if (!bNull && !Initial.Parse(Member.Type, Literal))
			{
				if (!Pin.IsContainer() && Pin.PinCategory == UEdGraphSchema_K2::PC_Class)
					return Fail(TEXT("Omit the TSubclassOf initializer or use nullptr. Select a class in Class Defaults for ") + Member.Name + TEXT("."));
				return Fail(TEXT("Expected a literal default for ") + Member.Type + TEXT(" ") + Member.Name + TEXT("."));
			}
		}
		return Expect(TEXT(";"));
	}

	bool Read(const UClingScriptBlueprint& Asset, FClingScriptDocument& Doc)
	{
		Doc.DelegateInsertAt = Skip();
		int32 Start = 0;
		bool bTextBeforeEngine = false;
		bool bEngineIncluded = false;
		while (Peek() == '#')
		{
			const int32 Directive = At;
			++At;
			if (!Expect(TEXT("include"))) return false;
			Skip();
			if (Peek() != '"' && Peek() != '<') return Fail(TEXT("Expected a literal include path."));
			const TCHAR End = Peek() == '"' ? '"' : '>';
			++At;
			const int32 IncludeStart = At;
			while (Peek() && Peek() != End && Peek() != '\n') ++At;
			if (Peek() != End) return Fail(TEXT("Unclosed include path."));
			const FString Include = Source.Mid(IncludeStart, At - IncludeStart);
			++At;
			// The mirror is never a C++ dependency. A physical include bypasses
			// asset identity, accepted declarations and the call-frame checks.
			const FString ScriptRoot(TEXT("ScriptBlueprint/"));
			const bool bScriptImport = Include.StartsWith(ScriptRoot, ESearchCase::CaseSensitive);
			if (!bScriptImport)
			{
				const FString Logical = Include.Replace(TEXT("\\"), TEXT("/"));
				const int32 Mirror = Logical.Find(ScriptRoot, ESearchCase::IgnoreCase, ESearchDir::FromEnd);
				if (Mirror >= 0 && (Mirror == 0 || Logical[Mirror - 1] == '/'))
				{
					const FString Tail = Logical.Mid(Mirror + ScriptRoot.Len());
					if (!Mirror || Logical.Left(Mirror).EndsWith(TEXT("EditorDocuments/")) || Tail.StartsWith(TEXT("Game/")))
						return Fail(TEXT("Use the Script Blueprint asset import, not an editor mirror: ") + ScriptRoot + Tail);
				}
			}
			if (bScriptImport)
			{
				FString Package = Include.Mid(ScriptRoot.Len() - 1);
				if (!Package.RemoveFromEnd(TEXT(".h"), ESearchCase::CaseSensitive) || !FPackageName::IsValidLongPackageName(Package))
					return Fail(TEXT("Use a Script Blueprint include such as \"ScriptBlueprint/Game/Combat/BP_Weapon.h\"."));
				const FString Base = FPackageName::GetShortName(Package);
				const FString Path = Package + TEXT(".") + Base;
				if (Path == Asset.GetPathName()) return Fail(TEXT("A Script Blueprint cannot include itself."));
				auto* Other = FindObject<UClingScriptBlueprint>(nullptr, *Path);
				if (!Other && FPackageName::DoesPackageExist(Package))
					Other = LoadObject<UClingScriptBlueprint>(nullptr, *Path);
				if (!Other || !Other->bNativeMethod || !Other->GeneratedClass || !Other->ParentClass || Other->MethodDocument.IsEmpty())
					return Fail(TEXT("Missing or unpublished Script Blueprint: ") + Include);
				const FString Type = FString(Other->ParentClass->GetPrefixCPP()) + Base;
				if (!ClingScriptMethodEditor::IsMemberName(Type) || (Imports.Contains(Type + TEXT("*")) && Imports[Type + TEXT("*")] != Path))
					return Fail(TEXT("Invalid or ambiguous Script Blueprint type: ") + Type);
				Imports.Add(Type + TEXT("*"), Path);
				VisibleClasses.Add(Type, Path);
				Doc.Includes += Source.Mid(Start, Directive - Start);
				Start = At;
			}
			// NativeEditorPCM entry headers import UEEngine. If a textual header
			// such as CurveFloat.h parsed ChaosArchive.h before that import, Clang
			// sees incompatible definitions in the TU and the PCM (5.8 and 5.9).
			// Only prime a requested, literal entry. Keep user include order and
			// comments intact, and leave non-module builds alone.
			else if (!bEngineIncluded && (Include == TEXT("GameFramework/Actor.h") ||
				Include == TEXT("Engine/World.h") || Include == TEXT("Blueprint/UserWidget.h")))
			{
				if (bTextBeforeEngine)
					Doc.ModulePrefix = TEXT("#if __has_feature(modules)\n") + Source.Mid(Directive, At - Directive) + TEXT("\n#endif\n");
				bEngineIncluded = true;
			}
			else if (Include != TEXT("CoreMinimal.h") && Include != TEXT("UObject/Object.h"))
				bTextBeforeEngine = true;
			Doc.DelegateInsertAt = Skip();
		}
		Doc.Imports = Imports;
		Doc.Includes += Source.Mid(Start, At - Start);
		if (!FClingScriptDelegate::ReadDeclarations(*this, Doc)) return false;
		if (!Expect(TEXT("UCLASS")) || !ReadClassOptions(Asset, Doc) ||
			!Expect(TEXT("class"))) return false;
		Doc.DeclaredName = Identifier();
		if (!ClingScriptMethodEditor::IsMemberName(Doc.DeclaredName) ||
			!Doc.DeclaredName.StartsWith(ParentName(Asset).Left(1), ESearchCase::CaseSensitive) ||
			Doc.DeclaredName == ParentName(Asset) || Imports.Contains(Doc.DeclaredName + TEXT("*")))
			return Fail(TEXT("Use a unique C++ class name with the parent's U or A prefix."));
		if (!Expect(TEXT(":")) || !Expect(TEXT("public"))) return false;
		Skip();
		Doc.ParentBegin = At;
		if (!Expect(*ParentName(Asset))) return false;
		Doc.ParentEnd = At;
		TSet<const UClingScriptBlueprint*> Owners;
		for (const UClingScriptBlueprint* Owner = &Asset; Owner && Owner->ParentClass && Owner->GeneratedClass;
			Owner = UClingScriptBlueprintFactory::InlineParent(Owner->ParentClass))
		{
			if (Owners.Contains(Owner)) return Fail(TEXT("A Script Blueprint cannot inherit from itself."));
			Owners.Add(Owner);
			// An asset named Object uses the local fallback UScript. UObject
			// must still refer to the native class in a field constraint.
			if (Owner->ConflictsWithNativeClassName()) continue;
			const FString Type = FString(Owner->ParentClass->GetPrefixCPP()) + Owner->GetName();
			const FString Path = Owner->GetPathName();
			if (const auto* Imported = VisibleClasses.Find(Type); Imported && *Imported != Path)
				return Fail(TEXT("Ambiguous Script Blueprint class in the inheritance chain: ") + Type);
			VisibleClasses.Add(Type, Path);
			Doc.LocalClassPaths.Add(Path);
		}
		if (!Expect(TEXT("{")) ||
			!Expect(TEXT("GENERATED_BODY")) || !Expect(TEXT("(")) || !Expect(TEXT(")")) ||
			!Expect(TEXT("public")) || !Expect(TEXT(":"))) return false;
		TSet<FName> Names;
		for (;;)
		{
			Skip();
			if (Peek() == '}') break;
			if (Accept(TEXT(";"))) continue;
			FClingScriptDocument::FMember Member;
			Member.DeclarationLine = Line(At);
			Member.DeclarationOffset = At;
			if (Accept(TEXT("UPROPERTY")))
			{
				if (!ReadField(Doc, Member, Asset.ParentClass)) return false;
			}
			else if (IsDataMember())
			{
				if (!ReadNativeField(Member)) return false;
			}
			else if (!ReadMethod(Member, Accept(TEXT("UFUNCTION")), Asset.ParentClass)) return false;
			Member.DeclarationEnd = At;

			if (!ClingScriptMethodEditor::IsMemberName(Member.Name)) return Fail(TEXT("Invalid or reserved C++ member name: ") + Member.Name);
			const FName Key(*Member.Name);
			if (Member.bCppVirtual && FClingCppMethodReader::RequiresNativeLifetime(Member.Name))
				return Fail(TEXT("Keep ") + Member.Name +
					TEXT(" on a native class. Script virtual methods require a live game-thread binding outside object initialization and garbage collection."));
			if (Member.bCppVirtual && Asset.ParentClass && Asset.ParentClass->FindFunctionByName(Key))
				return Fail(TEXT("This is a reflected function. Use a Blueprint override instead of a C++ virtual method: ") + Member.Name);
			if (Key == UEdGraphSchema_K2::FN_UserConstructionScript) return Fail(TEXT("Construction Script is reserved."));
			if (Names.Contains(Key)) return Fail(TEXT("Duplicate Blueprint member: ") + Member.Name);
			Names.Add(Key);
			const bool bKnownField = Asset.NewVariables.ContainsByPredicate([&](const FBPVariableDescription& V) { return V.VarName == Key; });
			const bool bKnownGraph = Asset.FunctionGraphs.ContainsByPredicate([&](const UEdGraph* G) { return G && G->GetFName() == Key; });
			if (Member.bOverride)
			{
				if (!FClingScriptDocument::CanOverride(Asset.ParentClass, Key))
					return Fail(TEXT("No overridable Script Blueprint function named ") + Member.Name);
				if (Member.SpecifiersEnd == 0)
					Member.bPure = Asset.ParentClass->FindFunctionByName(Key)->HasAnyFunctionFlags(FUNC_BlueprintPure);
			}
			if (!Member.bOverride && !bKnownField && !bKnownGraph && FKismetNameValidator(&Asset).IsValid(Member.Name) != EValidatorResult::Ok)
				return Fail(TEXT("This name conflicts with a Blueprint member: ") + Member.Name);
			Doc.Members.Add(MoveTemp(Member));
		}
		Doc.InsertAt = At++;
		if (!Expect(TEXT(";"))) return false;
		Skip();
		if (At != Source.Len()) return Fail(TEXT("Unexpected code after the class."));
		if (!Error.IsEmpty()) return false;
		// Do not infer a rename from unrelated text. An incorrect guess destroys
		// Blueprint pin references and any saved value attached to the old GUID.
		for (const FBPVariableDescription& Variable : Asset.NewVariables)
		{
			const auto* Field = Doc.Find(Variable.VarName.ToString());
			if (Field && !Field->bMethod && !Field->bCppField && Variable.VarType.PinCategory == UEdGraphSchema_K2::PC_MCDelegate)
			{
				const auto* Delegate = Doc.FindDelegate(Field->Type);
				if (!Delegate || !Variable.HasMetaData(FClingScriptDelegate::SignatureKey) ||
					!Variable.GetMetaData(FClingScriptDelegate::SignatureKey).Equals(Delegate->Signature, ESearchCase::CaseSensitive))
					return Fail(TEXT("Keep the type and signature of published dispatcher ") + Variable.VarName.ToString() + TEXT("."));
				continue;
			}
			if (!Field || Field->bMethod || Field->bCppField || Variable.VarType != Field->FieldPin)
				return Fail(TEXT("Keep the name and type of published property ") + Variable.VarName.ToString() + TEXT("."));
		}
		for (const UEdGraph* Graph : Asset.FunctionGraphs)
		{
			if (!Graph || Graph->GetFName() == UEdGraphSchema_K2::FN_UserConstructionScript) continue;
			const auto* Method = Doc.Find(Graph->GetName());
			// Omitting a complete method is a draft deletion. Check graph ownership
			// and users when publishing, before changing any live graph.
			if (Method && (!Method->bMethod || Method->IsCppOnly())) return Fail(TEXT("Keep UFUNCTION on published method ") + Graph->GetName() + TEXT("."));
		}
		return true;
	}
};
}

bool FClingScriptDocument::CanOverride(const UClass* Parent, FName Name)
{
	const auto* Function = Parent ? Parent->FindFunctionByName(Name) : nullptr;
	return Function && Cast<UClingScriptBlueprint>(Function->GetOuterUClass()->ClassGeneratedBy) &&
		!Function->HasAnyFunctionFlags(FUNC_Final | FUNC_Private | FUNC_Static | FUNC_Net) &&
		UEdGraphSchema_K2::CanKismetOverrideFunction(Function);
}

FString FClingScriptDocument::FMember::Signature() const
{
	return bMethod ? Declaration() + (bOverride ? TEXT(" override") : TEXT("")) : Type + TEXT(" ") + Name;
}

const FClingScriptDocument::FMember* FClingScriptDocument::Find(const FString& Name) const
{
	return Members.FindByPredicate([&](const FMember& M) { return M.Name == Name; });
}

const FClingScriptDocument::FMember* FClingScriptDocument::AtLine(int32 Line) const
{
	for (const auto& Delegate : Delegates)
	{
		if (!Delegate.IsNative() && Line >= Delegate.FirstLine && Line <= Delegate.LastLine)
			return Members.FindByPredicate([&](const auto& M)
			{
				return !M.bMethod && !M.bCppField && M.Type == Delegate.Type;
			});
	}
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

FString FClingScriptDocument::WithoutInitializer(const FMember& Field) const
{
	if (Field.bMethod || Field.bCppField || !Field.bHasInitializer) return Text;

	// Begin/End delimit just the literal. Strip the '=', braces and literal
	// but keep comments between the tokens, even if they contain '=', '}' or ';'.
	FString Error, Result = Text.Left(Field.SignatureEnd);
	FClingScriptDeclarationReader Reader(Text, Error);
	Reader.At = Field.SignatureEnd;
	auto KeepComments = [&]
	{
		const int32 Start = Reader.At;
		Reader.Skip();
		const FString Gap = Text.Mid(Start, Reader.At - Start);
		if (Gap.Contains(TEXT("/")) || Gap.Contains(TEXT("\n"))) Result += Gap;
	};
	KeepComments();
	if (Reader.Peek() == '=') { ++Reader.At; KeepComments(); }
	const bool bBraced = Reader.Peek() == '{';
	if (bBraced) { ++Reader.At; KeepComments(); }
	if (Reader.At != Field.Begin) return Text;
	Reader.At = Field.End;
	if (bBraced)
	{
		KeepComments();
		if (Reader.Peek() != '}') return Text;
		++Reader.At;
	}
	return Result + Text.Mid(Reader.At);
}

FString FClingScriptDocument::WithoutMember(const FMember& Member) const
{
	if (Member.DeclarationEnd <= Member.DeclarationOffset || Member.DeclarationEnd > Text.Len()) return Text;
	int32 Start = Member.DeclarationOffset;
	int32 End = Member.DeclarationEnd;
	// Preserve adjacent comments, raw strings, inline neighbours and the file's newline convention.
	while (Start > 0 && (Text[Start - 1] == ' ' || Text[Start - 1] == '\t')) --Start;
	while (End < Text.Len() && (Text[End] == ' ' || Text[End] == '\t')) ++End;
	if (End < Text.Len() && Text[End] == '\r') ++End;
	if ((Start == 0 || Text[Start - 1] == '\n') && End < Text.Len() && Text[End] == '\n')
		return Text.Left(Start) + Text.Mid(End + 1);
	return Text.Left(Member.DeclarationOffset) + Text.Mid(Member.DeclarationEnd);
}

FString FClingScriptDocument::AppendField(const FString& Type, const FString& Name) const
{
	using namespace ClingScriptDeclaration;
	// A new Blueprint variable starts with the type default. Only an explicit
	// choice in the initializer row should put a literal into the source.
	const FString NewMember = FieldText(Type, Name, {});
	// Keep variables grouped above the first function in a new document. Do
	// not move existing comments when the user has chosen another ordering.
	if (const auto* First = Members.FindByPredicate([](const FMember& M) { return M.bMethod; }))
	{
		int32 Index = First->DeclarationOffset;
		while (Index > 0 && (Text[Index - 1] == ' ' || Text[Index - 1] == '\t')) --Index;
		if (Index > 0 && Text[Index - 1] == '\n')
			return Text.Left(Index) + NewMember + TEXT("\n") + Text.Mid(Index);
	}
	return Text.Left(InsertAt) + TEXT("\n") + NewMember + Text.Mid(InsertAt);
}

FString FClingScriptDocument::AppendMethod(const FString& Signature) const
{
	const FString Body = Signature.TrimStart().StartsWith(TEXT("void "), ESearchCase::CaseSensitive) ?
		TEXT("\t\t") : TEXT("\t\treturn {};");
	return Text.Left(InsertAt) + TEXT("\n") + ClingScriptDeclaration::MethodText(Signature, Body) + Text.Mid(InsertAt);
}

FString FClingScriptDocument::DefaultMethodBody(const FClingMethodSignature& Signature)
{
	return Signature.HasReturn() ? TEXT("\t\treturn {};") : TEXT("\t\t");
}

FString FClingScriptDocument::WriteMethod(const FMember* Member, const FClingMethodSignature& Signature) const
{
	// The form completes imports while editing. The compiler only sees
	// explicit, static includes and never rewrites the accepted document.
	FString Prefix;
	TSet<FString> Added;
	auto Require = [&](const FString& Type, const FString& Path)
	{
		if (Path.IsEmpty() || LocalClassPaths.Contains(Path) || Added.Contains(Path) || Imports.FindRef(Type) == Path) return;
		const FString Package = FPackageName::ObjectPathToPackageName(Path);
		if (Package.StartsWith(TEXT("/Game/")) && FPackageName::IsValidLongPackageName(Package))
		{
			Prefix += TEXT("#include \"ScriptBlueprint") + Package + TEXT(".h\"\n");
			Added.Add(Path);
		}
	};
	for (const auto& Param : Signature.Parameters) Require(Param.Type, Param.ScriptPath);
	for (const auto& Ref : Signature.ScriptClassPaths) Require(Ref.Key + TEXT("*"), Ref.Value);
	if (!Member && (Signature.bOverride || Signature.bCppOverride))
	{
		FClingMethodSignature Override = Signature;
		TArray<FString> Args;
		for (auto& Param : Override.Parameters)
		{
			Args.Add(Param.Name);
			Param.Default.Reset();
		}
		const FString Declaration = Override.bCppOverride ? Override.VirtualDeclaration(Override.Name) : Override.Declaration(false, false);
		const FString Method = TEXT("\n\t") + Declaration + TEXT(" override\n\t{\n\t\t") +
			(Override.HasReturn() ? TEXT("return ") : TEXT("")) + TEXT("Super::") + Override.Name +
			TEXT("(") + FString::Join(Args, TEXT(", ")) + TEXT(");\n\t}\n");
		return Prefix + Text.Left(InsertAt) + Method + Text.Mid(InsertAt);
	}
	FString Indent = TEXT("\t");
	if (Member)
	{
		int32 Start = Member->DeclarationOffset;
		while (Start && (Text[Start - 1] == '\t' || Text[Start - 1] == ' ')) --Start;
		Indent = Text.Mid(Start, Member->DeclarationOffset - Start);
	}
	FString Macro = Signature.FunctionMacro(true, Indent);
	if (Text.Contains(TEXT("\r\n"))) Macro.ReplaceInline(TEXT("\n"), TEXT("\r\n"));
	if (!Member)
	{
		const FString Body = DefaultMethodBody(Signature);
		const FString Method = TEXT("\n\t") + Macro + TEXT("\n\t") + Signature.Declaration() + TEXT("\n\t{\n") + Body + TEXT("\n\t}\n");
		return Prefix + Text.Left(InsertAt) + Method + Text.Mid(InsertAt);
	}
	FString Updated = Member->Declaration().Equals(Signature.Declaration(), ESearchCase::CaseSensitive)
		? Text : ReplaceSignature(*Member, Signature.Declaration());
	if (!Member->FunctionMacro().Equals(Signature.FunctionMacro(), ESearchCase::CaseSensitive))
		Updated = Updated.Left(Member->DeclarationOffset) + Macro + Updated.Mid(Member->SpecifiersEnd);
	return Prefix + Updated;
}

bool FClingScriptDocument::HasSignatureComments(const FMember& Member) const
{
	FString Reason;
	FClingScriptDeclarationReader Scan(Text, Reason);
	Scan.At = Member.DeclarationOffset;
	while (Scan.At < Member.SignatureEnd)
	{
		if (Scan.Peek() == '"')
		{
			if (!Scan.Quoted()) return true;
			continue;
		}
		if (Scan.Peek() == '/' && (Scan.Peek(1) == '*' || Scan.Peek(1) == '/')) return true;
		++Scan.At;
	}
	return false;
}

FString FClingScriptDocument::ReplaceSignature(const FMember& Member, const FString& Signature) const
{
	if (!Member.bMethod) return Text;
	return Text.Left(Member.SignatureBegin) + Signature + Text.Mid(Member.SignatureEnd);
}

FString FClingScriptDocument::WithTypeIncludes(const FMember& Member) const
{
	if (Member.IsCppOnly()) return Text;
	TArray<FString> Headers;
	auto Add = [&](const UObject* Object)
	{
		const auto* Native = Cast<UField>(Object);
		if (!Native || !Native->GetOutermost()->HasAnyPackageFlags(PKG_CompiledIn) ||
			Native->GetOutermost()->GetName() == TEXT("/Script/CoreUObject")) return;
		FString Path = Native->GetMetaData(TEXT("IncludePath"));
		if (Path.IsEmpty())
		{
			Path = Native->GetMetaData(TEXT("ModuleRelativePath"));
			if (!Path.RemoveFromStart(TEXT("Public/")) && !Path.RemoveFromStart(TEXT("Classes/"))) return;
		}
		Path.ReplaceInline(TEXT("\\"), TEXT("/"));
		if (!Path.EndsWith(TEXT(".h")) || Path.EndsWith(TEXT(".generated.h")) || Path.Contains(TEXT("..")) ||
			Path.StartsWith(TEXT("/")) || Path.StartsWith(TEXT("Private/")) || Path.Contains(TEXT(":")) ||
			Path.Contains(TEXT("\"")) || Path.Contains(TEXT("\n")) || Path.Contains(TEXT("\r"))) return;
		Headers.AddUnique(MoveTemp(Path));
	};
	auto AddPin = [&](const FEdGraphPinType& Pin)
	{
		Add(Pin.PinSubCategoryObject.Get());
		if (Pin.IsMap()) Add(Pin.PinValueType.TerminalSubCategoryObject.Get());
	};
	auto Include = [&](const FString& Type)
	{
		if (Type == TEXT("void") || Imports.Contains(Type)) return;
		FString Reason;
		FEdGraphPinType Pin;
		if (ClingScriptMethodEditor::MakeMethodPin(Type, Pin, Reason, &Member.ScriptClassPaths)) AddPin(Pin);
	};
	if (const auto* Delegate = !Member.bMethod && !Member.bCppField ? FindDelegate(Member.Type) : nullptr)
	{
		if (!Delegate->IsNative())
			for (const auto& Input : Delegate->Inputs) Add(Input.Pin.PinSubCategoryObject.Get());
	}
	else if (!Member.bMethod) AddPin(Member.FieldPin);
	else Include(Member.Type);
	for (const auto& Param : Member.Parameters) Include(Param.Type);
	FString Prefix;
	const TCHAR* NL = Text.Contains(TEXT("\r\n")) ? TEXT("\r\n") : TEXT("\n");
	for (const auto& Path : Headers)
	{
		if (!Includes.Contains(TEXT("\"") + Path + TEXT("\"")) && !Includes.Contains(TEXT("<") + Path + TEXT(">")))
			Prefix += TEXT("#include \"") + Path + TEXT("\"") + NL;
	}
	return Prefix + Text;
}

FString FClingScriptDocument::EmptyClass(const UClingScriptBlueprint& Asset)
{
	using namespace ClingScriptDeclaration;
	return FString::Printf(TEXT("#include \"CoreMinimal.h\"\n\nUCLASS()\nclass %s : public %s\n{\n\tGENERATED_BODY()\n\npublic:\n};\n"),
		*ClassName(Asset), *ParentName(Asset));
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
	return Result + MethodText(FClingMethodSignature::Legacy(TEXT("Evaluate")).Declaration(), Asset.SourceCode) + TEXT("};\n");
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
