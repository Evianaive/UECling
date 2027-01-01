#include "Asset/ClingScriptCatalog.h"

#include "Asset/ClingCppMethodReader.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingSlateSymbols.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptBlueprint.h"
#include "Dom/JsonObject.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "UObject/UnrealType.h"

namespace ClingScriptCatalog
{
using EKind = FClingScriptSymbol::EKind;
static uint64 Epoch = 1;

static bool SafeHeader(const FString& Header)
{
	return (Header.EndsWith(TEXT(".h")) || Header.EndsWith(TEXT(".hpp"))) && FPaths::IsRelative(Header) &&
		!Header.Contains(TEXT("..")) && !Header.Contains(TEXT("\"")) && !Header.Contains(TEXT(":")) &&
		!Header.Contains(TEXT("\r")) && !Header.Contains(TEXT("\n")) && !Header.Contains(TEXT("\\"));
}

static FString PropertyType(const FProperty& Property)
{
	FString Extra;
	const FString Type = Property.GetCPPType(&Extra, CPPF_ArgumentOrReturnValue);
	return Type + Extra;
}

static FString FunctionDeclaration(const UFunction& Function, bool& bHasArgs)
{
	const FProperty* Result = Function.GetReturnProperty();
	FString Decl = (Result ? PropertyType(*Result) : FString(TEXT("void"))) + TEXT(" ") + Function.GetName() + TEXT("(");
	bHasArgs = false;
	for (TFieldIterator<FProperty> It(&Function); It && It->HasAnyPropertyFlags(CPF_Parm); ++It)
	{
		if (It->HasAnyPropertyFlags(CPF_ReturnParm)) continue;
		if (bHasArgs) Decl += TEXT(", ");
		bHasArgs = true;
		if (It->HasAnyPropertyFlags(CPF_ConstParm)) Decl += TEXT("const ");
		Decl += PropertyType(**It);
		if (It->HasAnyPropertyFlags(CPF_OutParm | CPF_ReferenceParm)) Decl += TEXT("&");
		Decl += TEXT(" ") + It->GetName();
	}
	return Decl + (Function.HasAnyFunctionFlags(FUNC_Const) ? TEXT(") const") : TEXT(")"));
}
}

FString FClingScriptSymbol::KindLabel() const
{
	switch (Kind)
	{
	case EKind::Function: return TEXT("UFunction");
	case EKind::Method: return TEXT("C++");
	case EKind::Field: return TEXT("Field");
	case EKind::Macro: return TEXT("Macro");
	default: return TEXT("Type");
	}
}

FString FClingScriptCatalog::Describe(const FClingMethodInterface& API)
{
	// The package name is taken from the registry at lookup time, so a rename
	// doesn't turn the old type name or old include into a new suggestion.
	if (API.Type.IsEmpty()) return {};
	FString Result;
	const auto Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Result);
	Writer->WriteObjectStart();
	Writer->WriteValue(TEXT("prefix"), API.Type.Left(1));
	Writer->WriteArrayStart(TEXT("members"));
	for (const auto& Field : API.Fields)
	{
		Writer->WriteObjectStart();
		Writer->WriteValue(TEXT("name"), Field.Key);
		if (API.InheritedOwners.Contains(FName(*Field.Key))) Writer->WriteValue(TEXT("inherited"), true);
		Writer->WriteValue(TEXT("decl"), Field.Value + TEXT(" ") + Field.Key);
		Writer->WriteObjectEnd();
	}
	// A newly named parent component can also collide with a child's
	// ordinary C++ member. Index both without exposing either as extra
	// script properties or duplicating the reflected fields above.
	for (const auto& Class : API.Classes)
	{
		for (const auto& Field : Class.Fields)
		{
			if (Field.bReflected && Field.ComponentClassPath.IsEmpty()) continue;
			Writer->WriteObjectStart();
			Writer->WriteValue(TEXT("name"), Field.Name);
			if (Class.AssetPath != API.AssetPath) Writer->WriteValue(TEXT("inherited"), true);
			Writer->WriteValue(TEXT("decl"), Field.Type + TEXT(" ") + Field.Name);
			if (!Field.ComponentClassPath.IsEmpty()) Writer->WriteValue(TEXT("component"), true);
			Writer->WriteObjectEnd();
		}
	}
	for (const auto& Method : API.Methods)
	{
		Writer->WriteObjectStart();
		Writer->WriteValue(TEXT("name"), Method.Name);
		if (API.InheritedOwners.Contains(FName(*Method.Name))) Writer->WriteValue(TEXT("inherited"), true);
		Writer->WriteValue(TEXT("decl"), Method.Declaration(true, false));
		Writer->WriteValue(TEXT("reflected"), !Method.IsCppOnly());
		Writer->WriteValue(TEXT("args"), !Method.Parameters.IsEmpty());
		Writer->WriteArrayStart(TEXT("imports"));
		for (const auto& P : Method.Parameters)
			if (!P.ScriptPath.IsEmpty()) Writer->WriteValue(FPackageName::ObjectPathToPackageName(P.ScriptPath));
		Writer->WriteArrayEnd();
		Writer->WriteObjectEnd();
	}
	Writer->WriteArrayEnd();
	Writer->WriteObjectEnd();
	Writer->Close();
	return Result;
}

TSet<FName> FClingScriptCatalog::DeclaredNames(const FString& Metadata)
{
	TSet<FName> Names;
	if (Metadata.IsEmpty() || Metadata == TEXT("-")) return Names;
	TSharedPtr<FJsonObject> Root;
	const TArray<TSharedPtr<FJsonValue>>* Members = nullptr;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Metadata), Root) || !Root ||
		!Root->TryGetArrayField(TEXT("members"), Members)) return Names;
	for (const auto& Value : *Members)
	{
		const TSharedPtr<FJsonObject>* Object = nullptr;
		FString Name;
		bool bInherited = false;
		if (Value->TryGetObject(Object) && (*Object)->TryGetStringField(TEXT("name"), Name) &&
			!((*Object)->TryGetBoolField(TEXT("inherited"), bInherited) && bInherited)) Names.Add(FName(*Name));
	}
	return Names;
}

void FClingScriptCatalog::Invalidate()
{
	++ClingScriptCatalog::Epoch;
}

void FClingScriptCatalog::AddType(const FString& Type, const FString& Header)
{
	if (!ClingScriptCatalog::SafeHeader(Header) || !ClingScriptMethodEditor::IsMemberName(Type) || Headers.FindPair(Type, Header)) return;
	Headers.Add(Type, Header);
	auto& Entry = Symbols.AddDefaulted_GetRef();
	Entry.Owner = Entry.Name = Entry.Declaration = Type;
	Entry.Header = Header;
}

FClingScriptCatalog FClingScriptCatalog::ForConsole()
{
	FClingScriptCatalog Result;
	// These are built-in type names. The Blueprint member-name validator
	// deliberately rejects them as user-defined identifiers.
	const auto CoreType = [&](const TCHAR* Type, const TCHAR* Header)
	{
		Result.Headers.Add(Type, Header);
		auto& Entry = Result.Symbols.AddDefaulted_GetRef();
		Entry.Owner = Entry.Name = Entry.Declaration = Type;
		Entry.Header = Header;
	};
	CoreType(TEXT("FString"), TEXT("Containers/UnrealString.h"));
	CoreType(TEXT("FName"), TEXT("UObject/NameTypes.h"));
	CoreType(TEXT("FVector"), TEXT("Math/Vector.h"));
	CoreType(TEXT("FRotator"), TEXT("Math/Rotator.h"));
	CoreType(TEXT("FText"), TEXT("Internationalization/Text.h"));
	const auto Method = [&](const TCHAR* Owner, const TCHAR* Name, const TCHAR* Declaration, bool bStatic = false)
	{
		FClingScriptSymbol& Entry = Result.Symbols.AddDefaulted_GetRef();
		Entry.Kind = FClingScriptSymbol::EKind::Method;
		Entry.Owner = Owner;
		Entry.Name = Name;
		Entry.Declaration = Declaration;
		Entry.bArguments = !Entry.Declaration.Contains(TEXT("()"));
		Entry.bStatic = bStatic;
		Entry.Header = Result.Headers.FindRef(Owner);
		if (Entry.Header.IsEmpty()) Entry.Header = ClingTypedScriptAssets::FindPublicTypeHeader(Owner);
	};
	for (const TCHAR* Name : {TEXT("ProjectDir"), TEXT("ProjectContentDir"), TEXT("ProjectConfigDir"),
		TEXT("ProjectPluginsDir"), TEXT("ProjectLogDir"), TEXT("EngineDir")})
		Method(TEXT("FPaths"), Name, *FString::Printf(TEXT("FString %s()"), Name), true);
	Method(TEXT("FPaths"), TEXT("ProjectSavedDir"), TEXT("const FString& ProjectSavedDir()"), true);
	Method(TEXT("FPaths"), TEXT("FileExists"), TEXT("bool FileExists(const FString& InPath)"), true);
	Method(TEXT("FPaths"), TEXT("DirectoryExists"), TEXT("bool DirectoryExists(const FString& InPath)"), true);
	Method(TEXT("FString"), TEXT("Len"), TEXT("int32 Len() const"));
	Method(TEXT("FString"), TEXT("IsEmpty"), TEXT("bool IsEmpty() const"));
	Method(TEXT("FString"), TEXT("Left"), TEXT("FString Left(int32 Count) const"));
	Method(TEXT("FString"), TEXT("Right"), TEXT("FString Right(int32 Count) const"));
	for (const TCHAR* Owner : {TEXT("FVector"), TEXT("FRotator"), TEXT("FName"), TEXT("FText")})
		Method(Owner, TEXT("ToString"), TEXT("FString ToString() const"));
	Method(TEXT("AActor"), TEXT("GetActorLocation"), TEXT("FVector GetActorLocation() const"));
	Method(TEXT("AActor"), TEXT("GetActorRotation"), TEXT("FRotator GetActorRotation() const"));
	Method(TEXT("AActor"), TEXT("GetActorTransform"), TEXT("const FTransform& GetActorTransform() const"));
	return Result;
}

void FClingScriptCatalog::AddAsset(const FString& Name, const FString& Header, const FString& Metadata, bool bBase)
{
	using EKind = FClingScriptSymbol::EKind;
	if (Metadata.IsEmpty() || Metadata == TEXT("-") || (!bBase && !ClingScriptCatalog::SafeHeader(Header))) return;
	TSharedPtr<FJsonObject> Root;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Metadata), Root) || !Root) return;
	FString Prefix;
	const TArray<TSharedPtr<FJsonValue>>* Members = nullptr;
	if (!Root->TryGetStringField(TEXT("prefix"), Prefix) || (Prefix != TEXT("A") && Prefix != TEXT("U")) ||
		!Root->TryGetArrayField(TEXT("members"), Members)) return;
	const FString Type = Prefix + Name;
	if (!bBase) AddType(Type, Header);
	for (const auto& Value : *Members)
	{
		const TSharedPtr<FJsonObject>* Object = nullptr;
		FClingScriptSymbol Symbol;
		if (!Value->TryGetObject(Object) || !(*Object)->TryGetStringField(TEXT("name"), Symbol.Name) ||
			!(*Object)->TryGetStringField(TEXT("decl"), Symbol.Declaration) || !ClingScriptMethodEditor::IsMemberName(Symbol.Name)) continue;
		bool bInherited = false;
		if (bBase && (*Object)->TryGetBoolField(TEXT("inherited"), bInherited) && bInherited) continue;
		// Live trees for this class and its ancestors are collected in Refresh.
		bool bComponent = false;
		if (bBase && (*Object)->TryGetBoolField(TEXT("component"), bComponent) && bComponent) continue;
		Symbol.Owner = bBase ? TEXT("Super") : Type;
		if (!bBase) Symbol.Header = Header;
		bool bReflected = false;
		Symbol.Kind = (*Object)->TryGetBoolField(TEXT("reflected"), bReflected) ? (bReflected ? EKind::Function : EKind::Method) : EKind::Field;
		(*Object)->TryGetBoolField(TEXT("args"), Symbol.bArguments);
		TArray<FString> Imports;
		if ((*Object)->TryGetStringArrayField(TEXT("imports"), Imports))
		{
			for (const FString& Package : Imports)
			{
				const FString Import = TEXT("ScriptBlueprint") + Package + TEXT(".h");
				if (Import != LocalHeader && Import != Header && FPackageName::IsValidLongPackageName(Package) &&
					ClingScriptCatalog::SafeHeader(Import)) Symbol.Dependencies.AddUnique(Import);
			}
		}
		(bBase ? Inherited : Symbols).Add(MoveTemp(Symbol));
	}
}

static void AppendReflectedMembers(UStruct* Type, const FString& Name, const FString& Header,
	TArray<FClingScriptSymbol>& Symbols, EFieldIterationFlags Flags)
{
	using namespace ClingScriptCatalog;
	if (UClass* Class = Cast<UClass>(Type))
	{
		TSet<FName> Seen;
		for (TFieldIterator<UFunction> It(Class, Flags); It; ++It)
		{
			if (Seen.Contains(It->GetFName())) continue;
			Seen.Add(It->GetFName());
			if (!It->HasAnyFunctionFlags(FUNC_Public) || It->HasAnyFunctionFlags(FUNC_Delegate | FUNC_MulticastDelegate) ||
				!ClingScriptMethodEditor::IsMemberName(It->GetName())) continue;
			auto& Entry = Symbols.AddDefaulted_GetRef();
			Entry.Kind = EKind::Function;
			Entry.Header = Header;
			Entry.Name = It->GetName();
			Entry.Owner = Name;
			Entry.bStatic = It->HasAnyFunctionFlags(FUNC_Static);
			Entry.Declaration = FunctionDeclaration(**It, Entry.bArguments);
		}
	}
	for (TFieldIterator<FProperty> It(Type, Flags); It; ++It)
	{
		if (!It->HasAnyPropertyFlags(CPF_NativeAccessSpecifierPublic)) continue;
		auto& Entry = Symbols.AddDefaulted_GetRef();
		Entry.Kind = EKind::Field;
		Entry.Header = Header;
		Entry.Name = It->GetName();
		Entry.Owner = Name;
		Entry.Declaration = PropertyType(**It) + TEXT(" ") + Entry.Name;
	}
}

void FClingScriptCatalog::AddNativeType(UStruct* Type, const FString& Source)
{
	if (!Type || Source.IsEmpty()) return;
	const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / ClingFileScripts::SourceDirectory()) + TEXT("/");
	FString Header = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), Source);
	if (!Header.StartsWith(Root)) return;
	Header.RightChopInline(Root.Len());
	if (!ClingScriptCatalog::SafeHeader(Header)) return;
	const FString Name = FString(Type->GetPrefixCPP()) + Type->GetName();
	if (!ClingScriptMethodEditor::IsMemberName(Name)) return;
	AddType(Name, Header);
	AppendReflectedMembers(Type, Name, Header, Symbols, EFieldIterationFlags::None);
}

void FClingScriptCatalog::Refresh(const UClingScriptBlueprint& Asset, bool bForce)
{
	using namespace ClingScriptCatalog;
	// SCS edits do not update the source draft or advance the asset registry
	// epoch. Refresh only this already-loaded chain, never scan other assets.
	FClingCppClass Tree;
	for (const auto* Owner = &Asset; Owner; Owner = UClingScriptBlueprintFactory::InlineParent(Owner->ParentClass))
		FClingScriptDocument::AppendComponentFields(*Owner, Tree);
	Components = MoveTemp(Tree.Fields);
	const auto& Native = ClingFileScripts::GetLatestReflection();
	if (!bForce && Revision == Epoch && Generation == Native.Generation) return;
	const bool bScanFiles = bForce || FileHeaders.Root.IsEmpty() || Generation != Native.Generation;
	Revision = Epoch;
	Generation = Native.Generation;
	Symbols.Reset();
	Inherited.Reset();
	PlainMembers.Reset();
	Headers.Reset();
	LegacyAssets.Reset();
	LocalHeader = TEXT("ScriptBlueprint") + Asset.GetOutermost()->GetName() + TEXT(".h");
	LocalAlias = Asset.ParentClass ? FString(Asset.ParentClass->GetPrefixCPP()) : FString(TEXT("U"));
	LocalName = LocalAlias + Asset.GetName();
	LocalAlias += TEXT("Script");
	ScriptParent = UClingScriptBlueprintFactory::InlineParent(Asset.ParentClass) ?
		FClingScriptDocument::BaseName(Asset.ParentClass) : FString();
	// The parent class chain is already loaded. Read each declaration from its
	// owner so a parent edit also refreshes grandchildren without opening peers.
	for (auto* BP = UClingScriptBlueprintFactory::InlineParent(Asset.ParentClass); BP;
		BP = UClingScriptBlueprintFactory::InlineParent(BP->ParentClass))
	{
		AddAsset(BP->GetName(), TEXT("ScriptBlueprint") + BP->GetOutermost()->GetName() + TEXT(".h"),
			BP->PublishedScriptAPI, true);
	}

	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
	TArray<FAssetData> Assets;
	Registry.GetAssetsByClass(UClingScriptBlueprint::StaticClass()->GetClassPathName(), Assets);
	for (const auto& Data : Assets)
	{
		const FString Package = Data.PackageName.ToString();
		const FString Name = Data.AssetName.ToString();
		if (Data.PackageName == Asset.GetOutermost()->GetFName() || !Package.StartsWith(TEXT("/Game/")) ||
			!ClingScriptMethodEditor::IsMemberName(Name) || FPackageName::GetShortName(Package) != Name) continue;
		FString Metadata;
		if (const auto* Peer = Cast<UClingScriptBlueprint>(Data.FastGetAsset(false)))
		{
			if (!Peer->bNativeMethod || Peer->MethodDocument.IsEmpty()) continue;
			Metadata = Peer->PublishedScriptAPI;
			if (Metadata.IsEmpty())
			{
				LegacyAssets.Add(Data.GetSoftObjectPath());
				continue;
			}
		}
		else if (!Data.GetTagValue(GET_MEMBER_NAME_CHECKED(UClingScriptBlueprint, PublishedScriptAPI), Metadata))
		{
			LegacyAssets.Add(Data.GetSoftObjectPath());
			continue;
		}
		AddAsset(Name, TEXT("ScriptBlueprint") + Package + TEXT(".h"), Metadata);
	}

	AddScriptFiles(bScanFiles);
}

void FClingScriptCatalog::RefreshConsole()
{
	const auto& Native = ClingFileScripts::GetLatestReflection();
	if (Revision && Generation == Native.Generation) return;
	*this = ForConsole();
	Revision = ClingScriptCatalog::Epoch;
	Generation = Native.Generation;
	AddScriptFiles(true);
}

void FClingScriptCatalog::AddScriptFiles(bool bScanFiles)
{
	const auto& Native = ClingFileScripts::GetLatestReflection();
	// The file service owns type registration. Header discovery also covers plain
	// C++ headers and generated Script Struct files while registration is pending.
	for (const auto& Info : Native.Classes) AddNativeType(ClingFileScripts::FindLatestClass(Info.ClassPath), Info.SourceFile);
	for (const auto& Info : Native.Structs) AddNativeType(ClingFileScripts::FindLatestStruct(Info.ClassPath), Info.SourceFile);
	// A class rename or body edit does not require rereading the project's files.
	if (bScanFiles) FileHeaders.Scan(FPaths::ProjectDir() / ClingFileScripts::SourceDirectory());
	for (const auto& Pair : FileHeaders.ByFile)
	{
		FString Path = Pair.Key;
		if (!FPaths::MakePathRelativeTo(Path, *(FileHeaders.Root + TEXT("/")))) continue;
		for (const FString& Name : Pair.Value.Names)
			AddType(Name, Path);
	}
}

void FClingScriptCatalog::ReadLegacyAssets(const UClingScriptBlueprint& Asset)
{
	// Loading an older package is an explicit browser action, never done on a keystroke.
	Refresh(Asset, true);
	const auto Paths = MoveTemp(LegacyAssets);
	for (const auto& Path : Paths)
	{
		auto* Peer = Cast<UClingScriptBlueprint>(Path.TryLoad());
		if (!Peer || Peer == &Asset || Peer->IsTemplate() || Peer->HasAnyFlags(RF_NeedLoad | RF_NeedPostLoad)) continue;
		AddAsset(Peer->GetName(), TEXT("ScriptBlueprint") + Peer->GetOutermost()->GetName() + TEXT(".h"),
			FClingScriptDocument::DescribeAccepted(*Peer));
	}
}

ClingTypedScriptAssets::FIncludeEdit FClingScriptCatalog::Includes(const FString& Old, const FString& Updated) const
{
	return ClingTypedScriptAssets::FindBlueprintIncludes(Headers, Old, Updated, ScriptParent);
}

TArray<FString> FClingScriptCatalog::ClassReferences(const FClingScriptDocument& Doc, bool bAutoInclude) const
{
	// Reuse the catalog, never load every candidate to populate a type menu.
	// An explicit path disambiguates a short name even in manual include mode.
	TArray<FString> Types;
	for (const auto& Pair : Doc.Imports)
		Types.Add(TEXT("TSubclassOf<") + Pair.Key.LeftChop(1) + TEXT(">"));
	if (bAutoInclude)
	{
		for (const auto& Pair : Headers)
		{
			if (!Pair.Value.StartsWith(TEXT("ScriptBlueprint/")) || Doc.Imports.Contains(Pair.Key + TEXT("*"))) continue;
			auto It = Headers.CreateConstKeyIterator(Pair.Key);
			++It;
			if (!It) Types.Add(TEXT("TSubclassOf<") + Pair.Key + TEXT(">"));
		}
	}
	Types.Sort();
	return Types;
}

// Read a plain project header only on the first built-in completion for that
// receiver. Never scan engine headers, expand macros, or guess access across
// a conditional. Reuse the script reader to skip comments and inline bodies.
static void ReadPlainMembers(const FString& Path, const FString& Owner, const FString& Header,
	TArray<FClingScriptSymbol>& Out)
{
	FString Text, Error;
	if (!FFileHelper::LoadFileToString(Text, *Path)) return;
	const auto Block = ClingTypedScriptAssets::ReadIncludes(Text);
	if (!Block.bSafe) return;
	FClingCppMethodReader Reader(Text, Error);
	Reader.At = FMath::Max(Block.End, Block.Insert);
	bool bPublic = false;
	for (;;)
	{
		bPublic = Reader.Accept(TEXT("struct"));
		if (!bPublic && !Reader.Accept(TEXT("class"))) return;
		FString Name = Reader.Identifier();
		if (Name.EndsWith(TEXT("_API"))) Name = Reader.Identifier();
		if (Reader.Accept(TEXT(";"))) continue;
		Reader.Accept(TEXT("final"));
		if (!Reader.Accept(TEXT("{"))) return;
		if (Name.Equals(Owner, ESearchCase::CaseSensitive)) break;
		if (!Reader.ScanUntil('}') || !Reader.Accept(TEXT("}")) || !Reader.Accept(TEXT(";"))) return;
	}
	while (!Reader.Accept(TEXT("}")))
	{
		if (Reader.Accept(TEXT(";"))) continue;
		const bool bOpen = Reader.Accept(TEXT("public"));
		if (bOpen || Reader.Accept(TEXT("private")) || Reader.Accept(TEXT("protected")))
		{
			if (!Reader.Accept(TEXT(":"))) return;
			bPublic = bOpen;
			continue;
		}
		const int32 Start = Reader.At;
		const bool bStatic = Reader.Accept(TEXT("static"));
		Reader.Accept(TEXT("inline"));
		Reader.Accept(TEXT("virtual"));
		Reader.Accept(TEXT("const"));
		FString Type;
		if (!Reader.Type(Type)) return;
		const bool bCtor = Type == Owner && Reader.Peek() == '(';
		Reader.Accept(TEXT("&"));
		const FString Name = bCtor ? Owner : Reader.Identifier();
		if (!ClingScriptMethodEditor::IsMemberName(Name)) return;
		const bool bMethod = Reader.Accept(TEXT("("));
		bool bArguments = false;
		if (bMethod)
		{
			if (!Reader.Accept(TEXT(")")))
			{
				bArguments = true;
				do { if (!Reader.SkipDefault()) return; } while (Reader.Accept(TEXT(",")));
				if (!Reader.Accept(TEXT(")"))) return;
			}
			Reader.Accept(TEXT("const"));
			Reader.Accept(TEXT("noexcept"));
		}
		const FString Declaration = Text.Mid(Start, Reader.At - Start).TrimEnd();
		if (Reader.Accept(TEXT("{")))
		{
			if (!Reader.ScanUntil('}') || !Reader.Accept(TEXT("}"))) return;
		}
		else
		{
			if (!bMethod && Reader.Accept(TEXT("=")) && !Reader.ScanUntil(';')) return;
			if (!Reader.Accept(TEXT(";"))) return;
		}
		if (!bPublic || bCtor || !Error.IsEmpty()) continue;
		auto& Entry = Out.AddDefaulted_GetRef();
		Entry.Owner = Owner;
		Entry.Name = Name;
		Entry.Declaration = Declaration;
		Entry.Header = Header;
		Entry.Kind = bMethod ? FClingScriptSymbol::EKind::Method : FClingScriptSymbol::EKind::Field;
		Entry.bStatic = bStatic;
		Entry.bArguments = bArguments;
	}
}

// The lexer already removed comments and literals. Count only commas in
// the innermost unclosed call, not commas in a completed nested expression.
static int32 FindOpenCall(const TArray<FString>& Words, int32& Argument)
{
	int32 Depth = 0;
	for (int32 I = Words.Num() - 1; I > 0; --I)
	{
		const FString& Token = Words[I];
		if (Token == TEXT(")") || Token == TEXT("]") || Token == TEXT("}")) ++Depth;
		else if (Token == TEXT("(") || Token == TEXT("[") || Token == TEXT("{"))
		{
			if (Depth) --Depth;
			else return Token == TEXT("(") && ClingScriptMethodEditor::IsMemberName(Words[I-1]) ? I : INDEX_NONE;
		}
		else if (!Depth && Token == TEXT(";")) break;
		else if (!Depth && Token == TEXT(",")) ++Argument;
	}
	return INDEX_NONE;
}

static void MarkArgument(FClingScriptSuggestion& Item, int32 Argument)
{
	const auto& Text = Item.Symbol.Declaration;
	int32 Begin = Text.Find(TEXT("("));
	if (Begin == INDEX_NONE) return;
	int32 Depth = 0;
	for (int32 I = ++Begin; I < Text.Len(); ++I)
	{
		const TCHAR C = Text[I];
		if (!Depth && (C == ',' || C == ')'))
		{
			if (Argument == 0)
			{
				while (Begin < I && FChar::IsWhitespace(Text[Begin])) ++Begin;
				Item.ArgStart = Begin;
				Item.ArgEnd = I;
				return;
			}
			if (C == ')') return;
			--Argument;
			Begin = I + 1;
		}
		else if (C == '<' || C == '(' || C == '[' || C == '{') ++Depth;
		else if (Depth && (C == '>' || C == ')' || C == ']' || C == '}')) --Depth;
	}
}

// Match a simple, explicitly typed receiver. More complex C++ expressions
// (auto, calls returning objects, casts, subscripts, templates) require a language service.
TArray<TSharedPtr<FClingScriptSuggestion>> FClingScriptCatalog::Suggest(const FString& BeforeCaret, const FString& Document,
	const FClingScriptDocument& Local, bool bBrowse, const FString& Filter)
{
	TArray<FString> Words;
	const bool bCode = ClingTypedScriptAssets::TokensBeforeCaret(BeforeCaret, Words);
	if (!bCode && !bBrowse) return {};
	int32 Argument = 0;
	const int32 Call = bBrowse ? INDEX_NONE : FindOpenCall(Words, Argument);
	// Always prefer a specific inner completion over an outer argument hint.
	auto Results = MatchTokens(Words, BeforeCaret, Document, Local, bBrowse, Filter, bCode, INDEX_NONE);
	if (!Results.IsEmpty() || Call == INDEX_NONE || Call > Words.Num()) return Results;
	Words.SetNum(Call);
	return MatchTokens(Words, BeforeCaret, Document, Local, false, Filter, true, Argument);
}

TArray<TSharedPtr<FClingScriptSuggestion>> FClingScriptCatalog::MatchTokens(TArray<FString>& Words,
	const FString& BeforeCaret, const FString& Document, const FClingScriptDocument& Local, bool bBrowse,
	const FString& Filter, bool bCode, int32 Argument)
{
	using EKind = FClingScriptSymbol::EKind;
	TArray<TSharedPtr<FClingScriptSuggestion>> Matches;
	const auto Included = ClingTypedScriptAssets::ReadIncludes(Document).Paths;
	const auto IsName = [](const FString& Word) { return !Word.IsEmpty() && (FChar::IsAlpha(Word[0]) || Word[0] == '_'); };
	const bool bCall = Argument != INDEX_NONE;
	FString Prefix;
	if (bCode && Words.Num() && IsName(Words.Last()) && (bCall || BeforeCaret.EndsWith(Words.Last(), ESearchCase::CaseSensitive)))
		Prefix = Words.Pop();
	FString Access, Target;
	if (bCode && Words.Num() >= 2 && (Words.Last() == TEXT("->") || Words.Last() == TEXT(".") || Words.Last() == TEXT("::")))
	{
		Access = Words.Pop();
		Target = Words.Pop();
	}
	if (!bBrowse && !bCall && Access.IsEmpty() && Prefix.Len() < 2) return Matches;

	// Drop tokens belonging to previous functions. A member declaration and the
	// function form both build their own context, including pending parameters.
	int32 Start = 0;
	int32 Depth = 0;
	for (int32 I = 0; I < Words.Num(); ++I)
	{
		if (Words[I] == TEXT("{")) ++Depth;
		else if (Words[I] == TEXT("}") && --Depth == 1) Start = I + 1;
	}
	TMap<FString, FString> Receivers;
	TMap<FString, FString> Operators;
	for (int32 I = Start; I + 1 < Words.Num(); ++I)
	{
		if (!Headers.Contains(Words[I]) && (bBrowse || Access.IsEmpty() ||
			ClingTypedScriptAssets::FindPublicTypeHeader(Words[I]).IsEmpty())) continue;
		int32 J = I + 1;
		const bool bPointer = Words[J] == TEXT("*");
		if (bPointer || Words[J] == TEXT("&")) ++J;
		if (Words.IsValidIndex(J) && Words[J] == TEXT("const")) ++J;
		if (!Words.IsValidIndex(J) || !IsName(Words[J])) continue;
		if (const auto* Known = Receivers.Find(Words[J]); Known && *Known != Words[I])
		{
			Receivers[Words[J]].Reset();
			continue;
		}
		Receivers.Add(Words[J], Words[I]);
		Operators.Add(Words[J], bPointer ? TEXT("->") : TEXT("."));
	}
	// A local variable with an explicit type shadows the component name.
	const auto* Component = Access == TEXT("->") && !Receivers.Contains(Target)
		? Components.FindByPredicate([&](const auto& F) { return F.Name == Target; }) : nullptr;
	if (Component)
	{
		FString Type = Component->Type;
		Type.RemoveFromStart(TEXT("TObjectPtr<"));
		Type.RemoveFromEnd(TEXT(">"));
		Receivers.Add(Target, MoveTemp(Type));
		Operators.Add(Target, TEXT("->"));
	}
	const bool bThis = Target == TEXT("this") && Access == TEXT("->");
	const bool bSuper = Target == TEXT("Super") && Access == TEXT("::");
	const FString Owner = Access == TEXT("::") ? Target : Receivers.FindRef(Target);
	const bool bMember = !Access.IsEmpty();
	TArray<FString> Terms;
	Filter.ParseIntoArrayWS(Terms);
	auto Consider = [&](const FClingScriptSymbol& Entry, bool bLocal)
	{
		if (!bBrowse && !Prefix.IsEmpty() && !Entry.Name.StartsWith(Prefix)) return;
		if (bCall && (!Entry.IsCall() || Entry.Name != Prefix)) return;
		const bool bWrongReceiver = bMember && (Entry.Kind == EKind::Type || (bLocal ? !(bThis || (bSuper && Entry.Owner == TEXT("Super"))) :
			(Owner != Entry.Owner || (Access == TEXT("::") ? !Entry.bStatic : Operators.FindRef(Target) != Access))));
		if (!bBrowse && bWrongReceiver) return;
		if (Terms.Num())
		{
			const FString Search = Entry.Owner + TEXT(" ") + Entry.Declaration + TEXT(" ") + Entry.Header + TEXT(" ") + Entry.KindLabel();
			for (const auto& Term : Terms) if (!Search.Contains(Term)) return;
		}
		const bool bAmbiguous = !bLocal && Headers.Num(Entry.Owner) > 1;
		if (!bBrowse && bAmbiguous && !Included.Contains(Entry.Header)) return;
		auto Result = MakeShared<FClingScriptSuggestion>();
		Result->Symbol = Entry;
		auto& Insert = Result->Insert;
		if (!bCode || bWrongReceiver)
			Result->Hint = TEXT("Move the cursor to a matching C++ expression.");
		else if (bAmbiguous && !Included.Contains(Entry.Header))
			Result->Hint = TEXT("Ambiguous type. Include the matching header explicitly.");
		else if (bLocal || Entry.Kind == EKind::Type || bMember)
			Insert = Entry.Name;
		else if (Entry.bStatic)
			Insert = Entry.Owner + TEXT("::") + Entry.Name;
		else
		{
			int32 Count = 0;
			for (const auto& Receiver : Receivers)
			{
				if (Receiver.Value != Entry.Owner) continue;
				++Count;
				Insert = Receiver.Key + Operators[Receiver.Key] + Entry.Name;
			}
			if (Count != 1)
			{
				Insert.Reset();
				Result->Hint = Count > 1 ? TEXT("Choose the instance in code, then type -> or .")
					: TEXT("Requires an instance of ") + Entry.Owner + TEXT(". Add a parameter or declare a local first.");
			}
		}
		if (!bBrowse && Insert.IsEmpty()) return;
		if (bBrowse && !Prefix.IsEmpty() && !Entry.Name.StartsWith(Prefix))
		{
			Insert.Reset();
			Result->Hint = TEXT("Place the cursor after a matching prefix or at an empty insertion point.");
		}
		if (!Insert.IsEmpty() && Entry.IsCall()) Insert += TEXT("()");
		Result->Replace = Prefix;
		Result->bInsideCall = bCall;
		if (bCall)
		{
			Insert.Reset();
			MarkArgument(*Result, Argument);
		}
		if (Result->Hint.IsEmpty()) Result->Hint = Entry.Header;
		Matches.Add(MoveTemp(Result));
	};
	if (!bBrowse && !bMember)
	{
		for (const auto& Macro : ClingSlate::Macros)
		{
			FClingScriptSymbol Entry;
			Entry.Name = Macro.Name;
			Entry.Declaration = Entry.Name + Macro.Parameters;
			Entry.Header = Macro.Header;
			Entry.Kind = EKind::Macro;
			Entry.bArguments = true;
			Consider(Entry, true);
		}
	}
	// Don't offer hundreds of unqualified StaticClass entries. A qualified
	// receiver can only acquire the selected script's logical import.
	if (!LocalAlias.IsEmpty() && (bThis || Access.IsEmpty() || Access == TEXT("::")))
	{
		FClingScriptSymbol Class;
		Class.Name = TEXT("StaticClass");
		Class.Declaration = TEXT("static UClass* StaticClass()");
		Class.Kind = EKind::Method;
		Class.bStatic = true;
		const bool bUnqualified = bThis || Access.IsEmpty();
		Class.Owner = bUnqualified ? FString(TEXT("this")) : Target;
		if (bUnqualified || bSuper || Target == LocalAlias || Target == LocalName)
			Consider(Class, bUnqualified || bSuper);
		else
		{
			for (auto It = Headers.CreateConstKeyIterator(Target); It; ++It)
			{
				if (!It.Key().Equals(Target, ESearchCase::CaseSensitive) || !It.Value().StartsWith(TEXT("ScriptBlueprint/"))) continue;
				Class.Header = It.Value();
				Consider(Class, false);
			}
		}
	}
	for (const auto& Field : Components)
	{
		FClingScriptSymbol Entry;
		Entry.Owner = TEXT("this");
		Entry.Name = Field.Name;
		Entry.Declaration = Field.Type + TEXT(" ") + Field.Name;
		Entry.Kind = EKind::Field;
		Consider(Entry, true);
	}
	for (const auto& Field : Local.Members)
	{
		FClingScriptSymbol Entry;
		Entry.Owner = TEXT("this");
		Entry.Name = Field.Name;
		Entry.Declaration = Field.bMethod ? Field.Signature() : Field.Type + TEXT(" ") + Field.Name;
		Entry.Kind = !Field.bMethod ? EKind::Field : (Field.IsCppOnly() ? EKind::Method : EKind::Function);
		Entry.bArguments = !Field.Parameters.IsEmpty() || (Field.IsCppOnly() && !Field.CppSignature.Contains(TEXT("()")));
		Consider(Entry, true);
	}
	for (const auto& Symbol : Inherited) Consider(Symbol, true);
	for (const auto& Symbol : Symbols) Consider(Symbol, false);
	if (!bBrowse && !Owner.IsEmpty() && Headers.Num(Owner) == 1)
	{
		if (!PlainMembers.Contains(Owner))
		{
			auto& Members = PlainMembers.Add(Owner);
			const FString& Header = Headers.FindChecked(Owner);
			const FString Path = FileHeaders.Root / Header;
			const auto* Info = FileHeaders.ByFile.Find(Path);
			if (Info && !Info->bScriptStruct && Info->Names.Contains(Owner) &&
				!Symbols.ContainsByPredicate([&](const auto& S) { return S.Owner == Owner && S.Kind != EKind::Type; }))
			{
				ReadPlainMembers(Path, Owner, Header, Members);
			}
		}
		for (const auto& Member : PlainMembers.FindChecked(Owner)) Consider(Member, false);
	}
	// Look up a single explicit native receiver, without enumerating or loading
	// assets or keeping raw UField pointers across reloads.
	if (!bBrowse && !Owner.IsEmpty() && !Headers.Contains(Owner) && !UE::IsSavingPackage() && !IsGarbageCollecting())
	{
		const FString Path = Component ? Component->ComponentClassPath : ClingTypedScriptAssets::FindPublicTypePath(Owner);
		UStruct* Type = Path.IsEmpty() ? nullptr : FindObject<UStruct>(nullptr, *Path);
		if (Type && (FString(Type->GetPrefixCPP()) + Type->GetName()).Equals(Owner, ESearchCase::CaseSensitive))
		{
			TArray<FClingScriptSymbol> Members;
			AppendReflectedMembers(Type, Owner, Component ? FString() : ClingTypedScriptAssets::FindPublicTypeHeader(Owner),
				Members, EFieldIterationFlags::IncludeSuper);
			for (const auto& Member : Members) Consider(Member, false);
		}
	}
	if (!bBrowse && !bMember && !bCall)
	{
		TArray<TPair<FString, FString>> Native;
		ClingTypedScriptAssets::FindPublicTypes(Prefix, Native);
		for (const auto& Pair : Native)
		{
			if (Headers.Contains(Pair.Key)) continue;
			FClingScriptSymbol Entry;
			Entry.Name = Entry.Declaration = Entry.Owner = Pair.Key;
			Entry.Header = Pair.Value;
			Consider(Entry, false);
		}
	}
	Matches.Sort([](const auto& A, const auto& B)
	{
		if (A->Insert.IsEmpty() != B->Insert.IsEmpty()) return B->Insert.IsEmpty();
		if (A->Symbol.Name != B->Symbol.Name) return A->Symbol.Name < B->Symbol.Name;
		if (A->Symbol.Owner != B->Symbol.Owner) return A->Symbol.Owner < B->Symbol.Owner;
		return A->Symbol.Header < B->Symbol.Header;
	});
	return Matches;
}
