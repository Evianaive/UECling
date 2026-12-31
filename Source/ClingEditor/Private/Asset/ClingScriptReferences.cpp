// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#include "Asset/ClingScriptReferences.h"

#include "Asset/ClingScriptDeclarationReader.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingTypedScriptSource.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Async/Async.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptBlueprint.h"
#include "Engine/MemberReference.h"
#include "FindInBlueprintManager.h"
#include "FindInBlueprints.h"
#include "Misc/Crc.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/UObjectIterator.h"

namespace ClingScriptReferences
{
static const FName Tag(TEXT("ClingScriptUsages"));
static FDelegateHandle TagHandle;
static constexpr int32 MaxResults = 2000;

static bool WordChar(TCHAR C) { return FChar::IsAlnum(C) || C == '_'; }

bool IsSymbol(const FString& Name)
{
	if (Name.IsEmpty() || FChar::IsDigit(Name[0])) return false;
	for (const TCHAR C : Name) if (!WordChar(C)) return false;
	return true;
}

FString WordAt(const FString& Text, int32 Offset)
{
	int32 End = FMath::Clamp(Offset, 0, Text.Len());
	int32 Begin = End;
	while (Begin > 0 && WordChar(Text[Begin - 1])) --Begin;
	while (End < Text.Len() && WordChar(Text[End])) ++End;
	return Text.Mid(Begin, End - Begin);
}

FQuery Query(const UClingScriptBlueprint& Asset, const FString& Name, bool bMember, bool bGlobal)
{
	FQuery Q;
	Q.Name = Name;
	Q.Target = Asset.GetPathName();
	Q.Type = FString(Asset.ParentClass ? Asset.ParentClass->GetPrefixCPP() : TEXT("U")) + Asset.GetName();
	Q.bGlobal = bGlobal;
	Q.bMember = bMember;
	if (bGlobal && bMember && Asset.GeneratedClass && IsSymbol(Name))
	{
		// Use the same class-qualified queries as My Blueprint. A graph may
		// have a node for a reflected property/function but not a C++ helper.
		if (auto* Function = Asset.GeneratedClass->FindFunctionByName(*Name))
			FindInBlueprintsHelpers::ConstructSearchTermFromFunction(Function, Q.BlueprintTerm);
		else if (auto* Property = FindFProperty<FProperty>(Asset.GeneratedClass, *Name))
		{
			FMemberReference Ref;
			Ref.SetFromField<FProperty>(Property, true, Property->GetOwnerClass());
			Q.BlueprintTerm = Ref.GetReferenceSearchString(Property->GetOwnerClass());
		}
	}
	return Q;
}

struct FToken
{
	FString Word;
	int32 Line, Column;
};

struct FUse
{
	FString Name, Receiver, Member;
	int32 Line, Column;
};

struct FIndex
{
	uint32 Revision = 0;
	bool bDeclaresFilter = false;
	TArray<FString> Imports;
	TArray<FString> Parents;
	TArray<FUse> Uses;
};

// FString's default equality folds case, whereas C++ identifiers do not.
template<typename Value>
struct TSymbolKeys : TDefaultMapHashableKeyFuncs<FString, Value, false>
{
	static bool Matches(const FString& A, const FString& B) { return A.Equals(B, ESearchCase::CaseSensitive); }
	static uint32 GetKeyHash(const FString& Key) { return FCrc::StrCrc32(*Key); }
};

template<typename Value>
using TSymbols = TMap<FString, Value, FDefaultSetAllocator, TSymbolKeys<Value>>;

static void Tokens(const FString& Source, TArray<FToken>& Out, TArray<FString>& Imports)
{
	FString Error;
	FClingScriptDeclarationReader Read(Source, Error);
	int32 Counted = 0, Line = 1, LineStart = 0;
	while (Read.Peek())
	{
		Read.Skip();
		if (!Read.Peek()) break;
		const int32 First = Read.At;
		const TCHAR Ch = Read.Peek();
		if (Ch == '#')
		{
			++Read.At;
			if (Read.Identifier() == TEXT("include"))
			{
				Read.Skip();
				if (Read.Peek() == '"')
				{
					const int32 Begin = Read.At + 1;
					if (Read.Quoted())
					{
						FString Include = Source.Mid(Begin, Read.At - Begin - 1);
						if (Include.RemoveFromStart(TEXT("ScriptBlueprint")) && Include.RemoveFromEnd(TEXT(".h")))
							Imports.AddUnique(Include + TEXT(".") + FPackageName::GetShortName(Include));
					}
				}
			}
			while (Read.Peek() && Read.Peek() != '\n') ++Read.At;
			continue;
		}
		if (Ch == '"' || Ch == '\'' || (Ch == 'R' && Read.Peek(1) == '"'))
		{
			Read.Quoted();
			continue;
		}
		if (WordChar(Ch))
		{
			while (WordChar(Read.Peek())) ++Read.At;
			if (Read.Peek() == '"' || Read.Peek() == '\'')
			{
				const FString Prefix = Source.Mid(First, Read.At - First);
				if (Prefix == TEXT("u") || Prefix == TEXT("U") || Prefix == TEXT("L") || Prefix == TEXT("u8") ||
					Prefix == TEXT("LR") || Prefix == TEXT("uR") || Prefix == TEXT("UR") || Prefix == TEXT("u8R"))
				{
					if (Prefix.EndsWith(TEXT("R"))) --Read.At;
					Read.Quoted();
					continue;
				}
			}
		}
		else if (!Read.Accept(TEXT("->")) && !Read.Accept(TEXT("::"))) ++Read.At;
		while (Counted < First)
		{
			if (Source[Counted++] == '\n') { ++Line; LineStart = Counted; }
		}
		Out.Add({Source.Mid(First, Read.At - First), Line, First - LineStart + 1});
	}
}

// The saved index contains identifiers, positions and simple receiver types,
// never source snippets, comments, literal values or the generated Worker text.
// This is a lexical index, not Clang overload resolution.
static FIndex Scan(const FString& Source, bool bFile = false, const FString& Filter = {})
{
	FIndex Result;
	Result.Revision = FCrc::StrCrc32(*Source);
	TArray<FToken> Words;
	Tokens(Source, Words, Result.Imports);
	const FString Empty;
	auto Word = [&](int32 I) -> const FString& { return Words.IsValidIndex(I) ? Words[I].Word : Empty; };
	static const TSet<FString> NonTypes = {TEXT("return"), TEXT("co_return"), TEXT("new"), TEXT("delete"),
		TEXT("case"), TEXT("else"), TEXT("throw"), TEXT("if"), TEXT("while"), TEXT("for"), TEXT("switch"),
		TEXT("this"), TEXT("using"), TEXT("public"), TEXT("protected"), TEXT("private")};
	struct FLocal { FString Type; int32 Depth; };
	TSymbols<FString> Fields;
	TSymbols<TArray<FLocal>> Locals;
	int32 Depth = 0, Parens = 0;
	FString Member, Class;
	for (int32 I = 0; I < Words.Num(); ++I)
	{
		const auto& Token = Words[I];
		const auto& Name = Token.Word;
		if (!bFile && !Depth && Name.Equals(TEXT("class"), ESearchCase::CaseSensitive)) Class = Word(I + 1);
		if (Name == TEXT("{")) { ++Depth; continue; }
		if (Name == TEXT("}"))
		{
			--Depth;
			for (auto It = Locals.CreateIterator(); It; ++It)
			{
				while (!It.Value().IsEmpty() && It.Value().Last().Depth > Depth) It.Value().Pop();
				if (It.Value().IsEmpty()) It.RemoveCurrent();
			}
			if (Depth <= 1) Member.Reset();
			continue;
		}
		if (Name == TEXT("(")) { ++Parens; continue; }
		if (Name == TEXT(")")) { Parens = FMath::Max(0, Parens - 1); continue; }
		if (Name == TEXT(";") && Depth == 1) Member.Reset();
		if (!IsSymbol(Name) || NonTypes.Contains(Name) || (!bFile && Depth < 1)) continue;
		const auto& Prev = Word(I - 1);
		const auto& Next = Word(I + 1);
		const bool bQualified = Prev == TEXT(".") || Prev == TEXT("->") || Prev == TEXT("::");
		// Recognize ordinary fields, locals and parameters, including T* and T&.
		if (!bQualified)
		{
			int32 J = I - 1;
			while (J >= 0 && (Word(J) == TEXT("*") || Word(J) == TEXT("&") || Word(J) == TEXT("const"))) --J;
			if (Word(J) == TEXT(">") && Word(J - 2) == TEXT("<")) --J;
			const auto& Type = Word(J);
			const bool bExpression = J < I - 1 && (Locals.Contains(Type) || Fields.Contains(Type) ||
				NonTypes.Contains(Word(J - 1)) || Word(J - 1) == TEXT("="));
			if (!bExpression && IsSymbol(Type) && !NonTypes.Contains(Type) && (Next == TEXT("(") || Next == TEXT(";") ||
				Next == TEXT("=") || Next == TEXT(",") || Next == TEXT(")") || Next == TEXT("{") || Next == TEXT("[")))
			{
				if (Depth == 1 && Parens == 0)
				{
					if (Name.Equals(Filter, ESearchCase::CaseSensitive)) Result.bDeclaresFilter = true;
					Member = Name;
					if (Next != TEXT("(")) Fields.Add(Name, Type);
				}
				else Locals.FindOrAdd(Name).Add({Type, FMath::Max(Depth, 2)});
				continue;
			}
		}
		if (!Filter.IsEmpty() && !Filter.Equals(Name, ESearchCase::CaseSensitive)) continue;
		FString Receiver;
		if (bQualified)
		{
			const FString& Object = Word(I - 2);
			if (Object.Equals(TEXT("this"), ESearchCase::CaseSensitive) || Object.Equals(TEXT("Self"), ESearchCase::CaseSensitive)
				|| (Prev == TEXT("::") && !Class.IsEmpty() && Object.Equals(Class, ESearchCase::CaseSensitive))) Receiver = TEXT("this");
			else if (Prev == TEXT("::")) Receiver = Object;
			else if (const auto* Local = Locals.Find(Object)) Receiver = Local->Last().Type;
			else if (const auto* Field = Fields.Find(Object)) Receiver = *Field;
			else Receiver = TEXT("?");
		}
		else if (Locals.Contains(Name)) continue;
		if (!bFile && Member.IsEmpty() && !bQualified) continue;
		Result.Uses.Add({Name, MoveTemp(Receiver), Member, Token.Line, Token.Column});
	}
	return Result;
}

bool DeclaresMember(const FString& Draft, const FString& Name)
{
	// The full SBP parser can load explicitly imported packages. A search only
	// needs the draft's declaration tokens, even when the draft is unfinished.
	return Scan(Draft, false, Name).bDeclaresFilter;
}

static void AddParents(const UClingScriptBlueprint& Asset, FIndex& Index)
{
	for (const UClass* C = Asset.ParentClass; C; C = C->GetSuperClass())
		if (auto* Parent = Cast<UClingScriptBlueprint>(C->ClassGeneratedBy))
			Index.Parents.Add(Parent->GetPathName());
}

// Keep a versioned, per-symbol index in editor package metadata. Old packages
// without a tag are reported, never silently loaded or resaved during a search.
static void AddTags(FAssetRegistryTagsContext Context)
{
	if (!Context.IsSaving() || Context.IsCooking()) return;
	auto* Asset = Cast<UClingScriptBlueprint>(Context.GetObject());
	if (!Asset) return;
	FString Data = TEXT("-");
	if (Asset->bNativeMethod && Asset->NativeScriptHeader.IsEmpty())
	{
		FIndex Index = Scan(Asset->bHasMethodDraft ? Asset->MethodDraft : Asset->MethodDocument);
		AddParents(*Asset, Index);
		Data = FString::Printf(TEXT("1|%u|%s|%s"), Index.Revision, *FString::Join(Index.Imports, TEXT(",")),
			*FString::Join(Index.Parents, TEXT(",")));
		for (const auto& Use : Index.Uses)
			Data += FString::Printf(TEXT("\n%s|%s|%s|%d|%d"), *Use.Name, *Use.Receiver, *Use.Member, Use.Line, Use.Column);
	}
	Context.AddTag(UObject::FAssetRegistryTag(Tag, MoveTemp(Data), UObject::FAssetRegistryTag::TT_Hidden));
}

static bool FromTag(const FString& Data, const FString& Name, FIndex& Index)
{
	if (Data == TEXT("-")) return true;
	if (!Data.StartsWith(TEXT("1|"))) return false;
	TArray<FString> Lines, Parts;
	Data.ParseIntoArrayLines(Lines);
	if (Lines.IsEmpty() || Lines[0].ParseIntoArray(Parts, TEXT("|"), false) != 4 ||
		!LexTryParseString(Index.Revision, *Parts[1])) return false;
	Parts[2].ParseIntoArray(Index.Imports, TEXT(","));
	Parts[3].ParseIntoArray(Index.Parents, TEXT(","));
	const FString Prefix = Name + TEXT("|");
	for (int32 I = 1; I < Lines.Num(); ++I)
	{
		if (!Lines[I].StartsWith(Prefix, ESearchCase::CaseSensitive)) continue;
		int32 Line, Column;
		if (Lines[I].ParseIntoArray(Parts, TEXT("|"), false) != 5 || !LexTryParseString(Line, *Parts[3]) ||
			!LexTryParseString(Column, *Parts[4]) || Line <= 0 || Column <= 0) return false;
		Index.Uses.Add({Name, Parts[1], Parts[2], Line, Column});
	}
	return true;
}

static void Append(const FQuery& Q, const FString& Target, const FIndex& Index, const FString& Text, bool bFile, FResults& Out)
{
	const bool bOwn = Q.Target == Target;
	const bool bParent = Index.Parents.Contains(Q.Target);
	const bool bImported = Index.Imports.Contains(Q.Target);
	TArray<FString> Lines;
	for (const auto& Use : Index.Uses)
	{
		if (!Use.Name.Equals(Q.Name, ESearchCase::CaseSensitive)) continue;
		bool bPossible = !Q.bMember || bFile;
		if (Q.bMember && !bFile)
		{
			const bool bSelf = Use.Receiver.IsEmpty() || Use.Receiver == TEXT("this");
			if (bSelf && !bOwn && !bParent) continue;
			if (Use.Receiver == TEXT("Super") && !bParent) continue;
			if (!bSelf && Use.Receiver != TEXT("Super"))
			{
				if (Use.Receiver.Equals(Q.Type, ESearchCase::CaseSensitive))
				{
					if (!bOwn && !bImported && !bParent) continue;
				}
				else if (Use.Receiver == TEXT("?") || Use.Receiver == TEXT("auto"))
				{
					if (!bOwn && !bImported && !bParent) continue;
					bPossible = true;
				}
				else continue; // a different statically named receiver
			}
			bPossible |= bParent && Use.Receiver != TEXT("Super") && Use.Receiver != Q.Type;
		}
		if (++Out.Total > MaxResults) continue;
		auto Hit = MakeShared<FHit>();
		Hit->Target = Target;
		Hit->Line = Use.Line;
		Hit->Column = Use.Column;
		Hit->Revision = Index.Revision;
		Hit->Member = Use.Member;
		Hit->bFile = bFile;
		Hit->bPossible = bPossible;
		if (Lines.IsEmpty() && !Text.IsEmpty()) Text.ParseIntoArrayLines(Lines, false);
		if (Lines.IsValidIndex(Use.Line - 1)) Hit->Text = Lines[Use.Line - 1].TrimStartAndEnd();
		Out.Matches.Add(MoveTemp(Hit));
	}
}

void FindInSource(const FQuery& Q, const FString& Target, const FString& Source, bool bFile, FResults& Results)
{
	if (Source.Contains(Q.Name, ESearchCase::CaseSensitive))
		Append(Q, Target, Scan(Source, bFile, Q.Name), Source, bFile, Results);
}

struct FInput
{
	FString Path, Text, Metadata;
	TArray<FString> Parents;
	bool bLoaded = false;
};

static TArray<FInput> Gather(const UClingScriptBlueprint& Asset)
{
	TArray<FInput> Inputs;
	TSet<FString> Loaded;
	auto Add = [&](const UClingScriptBlueprint& Script)
	{
		const FString Path = Script.GetPathName();
		if (Loaded.Contains(Path)) return;
		Loaded.Add(Path);
		if (!Script.bNativeMethod || !Script.NativeScriptHeader.IsEmpty()) return;
		FIndex Index;
		AddParents(Script, Index);
		Inputs.Add({Path, FClingScriptDocument::Read(Script), {}, MoveTemp(Index.Parents), true});
	};
	Add(Asset);
	// Include unsaved assets and drafts without touching the graph compiler.
	for (TObjectIterator<UClingScriptBlueprint> It; It; ++It)
		if (It->IsAsset() && !It->HasAnyFlags(RF_NeedLoad | RF_NeedPostLoad)) Add(**It);
	auto& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
	TArray<FAssetData> Assets;
	Registry.GetAssetsByClass(UClingScriptBlueprint::StaticClass()->GetClassPathName(), Assets, false);
	for (const auto& Data : Assets)
	{
		const FString Path = Data.GetSoftObjectPath().ToString();
		if (Loaded.Contains(Path)) continue;
		if (auto* Script = Cast<UClingScriptBlueprint>(Data.FastGetAsset(false)))
		{
			Add(*Script);
			continue;
		}
		FString Metadata;
		Data.GetTagValue(Tag, Metadata);
		if (Metadata != TEXT("-")) Inputs.Add({Path, {}, MoveTemp(Metadata), {}, false});
	}
	return Inputs;
}

void Startup()
{
	TagHandle = UObject::FAssetRegistryTag::OnGetExtraObjectTagsWithContext.AddStatic(&AddTags);
}

void Shutdown()
{
	UObject::FAssetRegistryTag::OnGetExtraObjectTagsWithContext.Remove(TagHandle);
	TagHandle.Reset();
}

FSearch::FSearch(const FQuery& Q, const UClingScriptBlueprint& Asset)
{
	check(IsInGameThread());
	GraphQuery = Q.BlueprintTerm;
	Cancelled = MakeShared<std::atomic_bool, ESPMode::ThreadSafe>(false);
	const FString Relative = ClingFileScripts::SourceDirectory();
	const FString Directory = Relative.IsEmpty() ? FString() : FPaths::ProjectDir() / Relative;
	auto Snapshot = Gather(Asset);
	if (!GraphQuery.IsEmpty())
		for (const auto& Input : Snapshot) ScriptPaths.Add(Input.Path);
	Scripts = Async(EAsyncExecution::ThreadPool,
		[Inputs = MoveTemp(Snapshot), Q, Directory, Cancel = Cancelled]
	{
		FResults Out;
		for (const auto& Input : Inputs)
		{
			if (Cancel->load()) return Out;
			FIndex Index;
			if (Input.bLoaded)
			{
				if (!Input.Text.Contains(Q.Name, ESearchCase::CaseSensitive)) continue;
				Index = Scan(Input.Text, false, Q.Name);
				Index.Parents = Input.Parents;
			}
			else if (!FromTag(Input.Metadata, Q.Name, Index))
			{
				Out.Missing.Add(FSoftObjectPath(Input.Path));
				continue;
			}
			Append(Q, Input.Path, Index, Input.Text, false, Out);
		}
		if (!Cancel->load() && !Directory.IsEmpty() && FPaths::DirectoryExists(Directory))
		{
			for (const auto& File : ClingTypedScriptAssets::FindScriptSourceFiles(Directory))
			{
				if (Cancel->load()) return Out;
				FString Text;
				if (!FFileHelper::LoadFileToString(Text, *File)) { ++Out.Unreadable; continue; }
				FindInSource(Q, File, Text, true, Out);
			}
		}
		return Out;
	});
}

FSearch::~FSearch()
{
	Cancelled->store(true);
	if (Graphs) Graphs->EnsureCompletion();
	if (Scripts.IsValid()) Scripts.Wait();
}

static void AddGraph(const FSearchResult& Root, const FSearchResult& Entry, FString Graph, FResults& Out)
{
	if (!Entry) return;
	if (Entry != Root && !Entry->Children.IsEmpty()) Graph = Entry->GetDisplayString().ToString();
	if (!Entry->Children.IsEmpty())
	{
		for (const auto& Child : Entry->Children) AddGraph(Root, Child, Graph, Out);
		return;
	}
	if (++Out.Total > MaxResults) return;
	auto Match = MakeShared<FHit>();
	Match->Target = Root->GetDisplayString().ToString();
	Match->Member = MoveTemp(Graph);
	Match->Text = Entry->GetDisplayString().ToString();
	Match->Root = Root;
	Match->Node = Entry;
	Out.Matches.Add(MoveTemp(Match));
}

bool FSearch::Poll(FResults& Out)
{
	// The first Find-in-Blueprints query can warm the project's index. Display
	// script calls first, and let Slate paint them before starting that work.
	if (Scripts.IsValid())
	{
		if (!Scripts.IsReady()) return false;
		Out = Scripts.Consume();
		if (GraphQuery.IsEmpty()) return true;
		Out.BlueprintProgress = 0;
		return false;
	}
	if (!Graphs)
	{
		FFindInBlueprintSearchManager::Get();
		Graphs = MakeUnique<FStreamSearch>(GraphQuery);
	}
	const bool bComplete = Graphs->IsComplete();
	TArray<FSearchResult> Roots;
	Graphs->GetFilteredItems(Roots);
	for (const auto& Root : Roots)
		if (Root && !ScriptPaths.Contains(Root->GetDisplayString().ToString())) AddGraph(Root, Root, {}, Out);
	if (!bComplete)
	{
		const float Progress = Graphs->GetPercentComplete();
		if (FMath::IsFinite(Progress))
			Out.BlueprintProgress = FMath::Clamp(FMath::RoundToInt(Progress * 100.f), 0, 99);
		return false;
	}
	Out.BlueprintProgress = INDEX_NONE;
	Out.UnindexedGraphs = Graphs->GetOutOfDateCount() + FFindInBlueprintSearchManager::Get().GetNumberUnindexedAssets();
	return true;
}
}
