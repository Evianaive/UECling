#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptCatalog.h"
#include "Asset/ClingScriptDefaults.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "BlueprintEditorLibrary.h"
#include "ClingScriptBlueprint.h"
#include "Editor.h"
#include "EditorUndoClient.h"
#include "Misc/ITransaction.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/SCS_Node.h"
#include "EdGraph/EdGraph.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/ScopeExit.h"
#include "ScopedTransaction.h"
#include "HAL/FileManager.h"
#include "Hash/Blake3.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/FileHelper.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectIterator.h"

void FClingScriptDocument::SetDraft(UClingScriptBlueprint& Asset, const FString& Text)
{
	if (Asset.bHasMethodDraft && Asset.MethodDraft.Equals(Text, ESearchCase::CaseSensitive)) return;
	Asset.Modify();
	Asset.bHasMethodDraft = true; // even an intentionally empty document is recoverable
	Asset.MethodDraft = Text;
}

void FClingScriptDocument::DiscardDraft(UClingScriptBlueprint& Asset)
{
	if (!Asset.bHasMethodDraft) return;
	Asset.Modify();
	Asset.bHasMethodDraft = false;
	Asset.MethodDraft.Reset();
}

namespace ClingScriptDocument
{
// Undo serializes the graph, but UFunctions and superclass links on the
// generated class are derived state. Rebuild them even after the tab closed.
static constexpr const TCHAR* StructureContext = TEXT("UECling.ScriptBlueprint.Structure");
class FStructureUndo final : public FSelfRegisteringEditorUndoClient
{
	mutable TWeakObjectPtr<UClingScriptBlueprint> Pending;
public:
	virtual bool MatchesContext(const FTransactionContext& Context, const TArray<TPair<UObject*, FTransactionObjectEvent>>&) const override
	{
		if (Context.Context != StructureContext) return false;
		Pending = Cast<UClingScriptBlueprint>(Context.PrimaryObject);
		return Pending.IsValid();
	}
	virtual void PostUndo(bool bSuccess) override
	{
		UClingScriptBlueprint* BP = Pending.Get();
		Pending.Reset();
		if (!bSuccess || !BP || !BP->ParentClass || BP->bBeingCompiled) return;
		FClingScriptCatalog::Invalidate();
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
		FKismetEditorUtilities::CompileBlueprint(BP, EBlueprintCompileOptions::SkipSave |
			EBlueprintCompileOptions::UseDeltaSerializationDuringReinstancing |
			EBlueprintCompileOptions::SkipNewVariableDefaultsDetection);
	}
	virtual void PostRedo(bool bSuccess) override { PostUndo(bSuccess); }
};
static TUniquePtr<FStructureUndo> StructureUndo;
static const TCHAR* EditContext(bool bStructural)
{
	if (!bStructural) return TEXT("UECling.ScriptBlueprint.Method");
	if (!StructureUndo && GEditor) StructureUndo = MakeUnique<FStructureUndo>();
	return StructureContext;
}

static FClingMethodInterface Interface(const FClingScriptDocument& Doc, const UClingScriptBlueprint& Asset)
{
	FClingMethodInterface API;
	API.Type = FString(Asset.ParentClass->GetPrefixCPP()) + Asset.GetName();
	API.AssetPath = Asset.GetPathName();
	API.Includes = Doc.Includes;
	for (const auto& Variable : Asset.NewVariables)
	{
		const auto* Field = Doc.Find(Variable.VarName.ToString());
		if (Field) API.Fields.Emplace(Field->Name, Field->Type);
	}
	for (const auto& Member : Doc.Members)
	{
		if (Member.bMethod && Member.HasCallFrame()) API.Methods.Add(Member);
	}
	return API;
}

static void ExportInterface(const FClingScriptDocument& Doc, const UClingScriptBlueprint& Asset)
{
	const FString Package = Asset.GetOutermost()->GetName();
	if (Asset.HasAnyFlags(RF_Transient) || !Asset.IsAsset() || !Asset.ParentClass || !Package.StartsWith(TEXT("/Game/")) ||
		!FPackageName::IsValidLongPackageName(Package) || !ClingScriptMethodEditor::IsMemberName(Asset.GetName())) return;
	const FString Relative = TEXT("ScriptBlueprint") + Package + TEXT(".h");
	const FString Path = FPaths::ProjectSavedDir() / TEXT("UECling/EditorDocuments") / Relative;
	const FString Header = Interface(Doc, Asset).Header(true);
	FString Old;
	if (FFileHelper::LoadFileToString(Old, *Path) && Old.Equals(Header, ESearchCase::CaseSensitive)) return;
	if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true) ||
		!FFileHelper::SaveStringToFile(Header, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		UE_LOG(LogTemp, Warning, TEXT("Could not generate the editor header %s"), *Relative);
}

static bool MakeProgram(const FClingScriptDocument& Doc, const UClingScriptBlueprint& Asset, FClingMethodProgram& Program,
	TArray<FClingMethodSignature>& Functions, FString& Error)
{
	for (const auto& Import : Doc.Imports)
	{
		const auto* Peer = FindObject<UClingScriptBlueprint>(nullptr, *Import.Value);
		FClingScriptDocument Other;
		if (!Peer || !Peer->ParentClass || !FClingScriptDocument::Parse(*Peer, Peer->MethodDocument, Other, Error))
		{
			Error = TEXT("Cannot import the accepted interface of ") + Import.Value + TEXT(". ") + Error;
			return false;
		}
		ExportInterface(Other, *Peer);
		FClingMethodInterface API = Interface(Other, *Peer);
		// Only expose calls whose argument types are visible in this translation
		// unit. The caller's own type is always available (Weapon->DamageFor(this)).
		API.Methods.RemoveAll([&](const auto& Method)
		{
			return Method.Parameters.ContainsByPredicate([&](const auto& Param)
			{
				if (Param.ScriptPath.IsEmpty() || Param.ScriptPath == Asset.GetPathName()) return false;
				const FString* Imported = Doc.Imports.Find(Param.Type);
				return !Imported || *Imported != Param.ScriptPath;
			});
		});
		Program.Interfaces.Add(Import.Key, MoveTemp(API));
	}
	Program.Includes = Doc.Includes;
	// Preserve the published layout even when the user reorders the text.
	for (const auto& Var : Asset.NewVariables)
	{
		const FClingScriptDocument::FMember* Field = Doc.Find(Var.VarName.ToString());
		Program.Fields.Emplace(Field->Name, Field->Type);
	}

	for (const FClingScriptDocument::FMember& Member : Doc.Members)
	{
		if (Member.bMethod)
		{
			Program.Methods.Emplace_GetRef(Member, Doc.Content(Member), Member.Line).DeclarationLine = Member.DeclarationLine;
			if (!Member.IsCppOnly()) Functions.Add(Member);
		}
		else if (!Program.Fields.ContainsByPredicate([&](const auto& Pair) { return Pair.Key == Member.Name; }))
		{
			Program.Fields.Emplace(Member.Name, Member.Type);
		}
	}
	return true;
}

// A local receipt identifies source this user already compiled in this project.
// No binary or callable address is trusted across Editor processes. Recompiling
// also revalidates transitive #includes with the active engine and toolchain.
static FString Receipt(const UClingScriptBlueprint& Asset)
{
	if (Asset.HasAnyFlags(RF_Transient) || !Asset.IsAsset() || Asset.MethodDocument.IsEmpty() || !Asset.MethodRevision.IsValid()) return {};
	const FString Input = Asset.GetPathName() + TEXT("\n") + Asset.MethodRevision.ToString() + TEXT("\n") + Asset.MethodDocument;
	const auto Digest = FBlake3::HashBuffer(*Input, uint64(Input.Len()) * sizeof(TCHAR));
	return FPaths::ProjectSavedDir() / TEXT("UECling/ScriptBlueprint/Accepted") / (LexToString(Digest) + TEXT(".txt"));
}

static void Remember(const UClingScriptBlueprint& Asset)
{
	const FString Path = Receipt(Asset);
	if (Path.IsEmpty() || IFileManager::Get().FileExists(*Path)) return;
	if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true) ||
		!FFileHelper::SaveStringToFile(Asset.GetPathName(), *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		UE_LOG(LogTemp, Warning, TEXT("Could not remember the accepted Script Blueprint %s for next session."), *Asset.GetPathName());
	}
}
}

bool FClingScriptDocument::RestoreAccepted(UClingScriptBlueprint& Asset, FString& Error)
{
	check(IsInGameThread());
	Error.Reset();
	if (Asset.HasCompiledMethod()) return true;
	if (!Asset.bNativeMethod || !Asset.GeneratedClass || Asset.Status == BS_Error ||
		FParse::Param(FCommandLine::Get(), TEXT("NoClingMethodRestore"))) return false;
	const FString Path = ClingScriptDocument::Receipt(Asset);
	FString Accepted;
	if (Path.IsEmpty() || !FFileHelper::LoadFileToString(Accepted, *Path) || Accepted != Asset.GetPathName()) return false;
	// Never call Compile here: there can be an unfinished draft on disk. Do
	// not touch K2 graphs, variables, defaults, undo state or package dirtiness.
	FClingScriptDocument Doc;
	if (!Parse(Asset, Asset.MethodDocument, Doc, Error)) return false;
	FClingMethodProgram Program;
	TArray<FClingMethodSignature> Functions;
	if (!ClingScriptDocument::MakeProgram(Doc, Asset, Program, Functions, Error)) return false;
	FClingMethodBinding Candidate;
	if (!Asset.PrepareMethods(Program, Candidate, Error)) return false;
	Candidate.Revision = Asset.MethodRevision;
	if (!Asset.PublishMethods(MoveTemp(Candidate), Error)) return false;
	ClingScriptDocument::ExportInterface(Doc, Asset);
	UE_LOG(LogTemp, Display, TEXT("Restored Script Blueprint methods for %s"), *Asset.GetPathName());
	// Bind this class before walking its imports. A -> B -> A therefore
	// terminates at the already published A. Never compile an imported draft.
	for (const auto& Pair : Doc.Imports)
	{
		TStrongObjectPtr<UClingScriptBlueprint> Peer(FindObject<UClingScriptBlueprint>(nullptr, *Pair.Value));
		if (!Peer || Peer->HasCompiledMethod()) continue;
		FString Detail;
		if (!RestoreAccepted(*Peer, Detail) && !Detail.IsEmpty())
			UE_LOG(LogTemp, Warning, TEXT("Script Blueprint dependency %s: %s"), *Pair.Value, *Detail);
	}
	return true;
}

void FClingScriptDocument::BeforePlay(bool)
{
	TArray<TStrongObjectPtr<UClingScriptBlueprint>> Pending;
	for (TObjectIterator<UClingScriptBlueprint> It; It; ++It)
	{
		if (It->bNativeMethod && !It->HasCompiledMethod() && It->IsAsset() && !It->HasAnyFlags(RF_NeedLoad | RF_NeedPostLoad))
			Pending.Emplace(*It);
	}
	for (const auto& Asset : Pending)
	{
		FString Error;
		if (!RestoreAccepted(*Asset, Error) && !Error.IsEmpty())
			UE_LOG(LogTemp, Warning, TEXT("Script Blueprint restore failed for %s: %s"), *Asset->GetPathName(), *Error);
	}
}

void FClingScriptDocument::DisconnectUndo()
{
	ClingScriptDocument::StructureUndo.Reset();
}

bool FClingScriptDocument::Reparent(UClingScriptBlueprint& Asset, UClass* Parent, FString& Error)
{
	Error.Reset();
	if (!Asset.CanCompileMethods(Error)) return false;
	UClass* Previous = Asset.ParentClass;
	const bool bInline = Asset.bNativeMethod;
	if (!GEditor || GEditor->PlayWorld || Asset.bBeingCompiled || !Previous || !Asset.GeneratedClass ||
		Asset.GeneratedClass->GetSuperClass() != Previous || Asset.Status == BS_Error ||
		bInline != Asset.NativeScriptHeader.IsEmpty())
	{
		Error = TEXT("Stop play and make sure the current Script Blueprint compiles before changing its parent.");
		return false;
	}
	if (Parent == Previous) return true;
	FString Header;
	if (!UClingScriptBlueprintFactory::IsSupportedParent(Parent) ||
		FCString::Strcmp(Previous->GetPrefixCPP(), Parent->GetPrefixCPP()) ||
		!UBlueprintEditorLibrary::CanReparentBlueprint(&Asset, Parent) ||
		!UClingScriptBlueprintFactory::ResolveNativeHeader(*Parent, Header) || bInline != Header.IsEmpty())
	{
		Error = bInline ? TEXT("Choose a compatible native Blueprint base of the same kind.")
			: TEXT("Choose a compatible, built C++ script parent with a project header.");
		return false;
	}

	// Both documents can contain comments or string literals naming the old
	// parent. Change the exact base token and leave unfinished method bodies alone.
	FClingScriptDocument Accepted, Draft;
	const FString BaseName = FString(Parent->GetPrefixCPP()) + Parent->GetName();
	auto Prepare = [&](const FString& Source, FClingScriptDocument& Doc)
	{
		if (!Parse(Asset, Source, Doc, Error)) return false;
		for (const FMember& M : Doc.Members)
		{
			const FName Name(*M.Name);
			if (FindFProperty<FProperty>(Parent, Name) || Parent->FindFunctionByName(Name))
			{
				Error = TEXT("The new parent already declares ") + M.Name + TEXT(". Choose another parent or resolve the conflict first.");
				return false;
			}
		}
		Doc.Text = Source.Left(Doc.ParentBegin) + BaseName + Source.Mid(Doc.ParentEnd);
		return true;
	};
	if (bInline && ((!Asset.MethodDocument.IsEmpty() && !Prepare(Asset.MethodDocument, Accepted)) ||
		(Asset.bHasMethodDraft && !Prepare(Asset.MethodDraft, Draft)))) return false;
	for (const auto& Var : Asset.NewVariables)
	{
		if (FindFProperty<FProperty>(Parent, Var.VarName) || Parent->FindFunctionByName(Var.VarName))
		{
			Error = TEXT("The new parent already declares ") + Var.VarName.ToString();
			return false;
		}
	}
	if (Asset.SimpleConstructionScript)
	{
		for (const USCS_Node* Node : Asset.SimpleConstructionScript->GetAllNodes())
		{
			if (Node && (FindFProperty<FProperty>(Parent, Node->GetVariableName()) || Parent->FindFunctionByName(Node->GetVariableName())))
			{
				Error = TEXT("The new parent conflicts with component ") + Node->GetVariableName().ToString();
				return false;
			}
		}
	}
	const FString OldDocument = Asset.MethodDocument;
	const FString OldDraft = Asset.MethodDraft;
	const FString OldHeader = Asset.NativeScriptHeader;
	FScopedTransaction Edit(ClingScriptDocument::EditContext(true), INVTEXT("Reparent Script Blueprint"), &Asset);
	Asset.Modify();
	if (Asset.SimpleConstructionScript)
	{
		Asset.SimpleConstructionScript->Modify();
		for (USCS_Node* Node : Asset.SimpleConstructionScript->GetAllNodes())
			if (Node) Node->Modify();
	}
	if (bInline)
	{
		if (!OldDocument.IsEmpty()) Asset.MethodDocument = Accepted.Text;
		if (Asset.bHasMethodDraft) Asset.MethodDraft = Draft.Text;
	}
	else Asset.NativeScriptHeader = Header;
	UBlueprintEditorLibrary::ReparentBlueprint(&Asset, Parent);
	if (Asset.Status == BS_Error || Asset.ParentClass != Parent || !Asset.GeneratedClass ||
		Asset.GeneratedClass->GetSuperClass() != Parent || !Asset.SkeletonGeneratedClass ||
		Asset.SkeletonGeneratedClass->GetSuperClass() != Parent)
	{
		Asset.MethodDocument = OldDocument;
		Asset.MethodDraft = OldDraft;
		Asset.NativeScriptHeader = OldHeader;
		if (Asset.ParentClass != Previous) UBlueprintEditorLibrary::ReparentBlueprint(&Asset, Previous);
		Edit.Cancel();
		Error = TEXT("Blueprint reparenting failed. See the Blueprint compiler log.");
		return false;
	}
	// Inline bindings receive UObject* and reflected field addresses, never a
	// baked-in base layout. Parent prefix, fields and method bodies are unchanged.
	if (bInline && !OldDocument.IsEmpty() && Asset.HasCompiledMethod())
	{
		ClingScriptDocument::ExportInterface(Accepted, Asset);
		ClingScriptDocument::Remember(Asset);
	}
	Asset.MarkPackageDirty();
	return true;
}

FString FClingScriptDocument::DescribeAccepted(const UClingScriptBlueprint& Asset)
{
	if (!Asset.bNativeMethod || !Asset.ParentClass || Asset.MethodDocument.IsEmpty()) return {};
	if (!Asset.PublishedScriptAPI.IsEmpty()) return Asset.PublishedScriptAPI;
	// Compatibility for loaded assets saved before the registry tag was introduced.
	FClingScriptDocument Accepted;
	FString Error;
	return Parse(Asset, Asset.MethodDocument, Accepted, Error)
		? FClingScriptCatalog::Describe(ClingScriptDocument::Interface(Accepted, Asset)) : FString();
}

bool FClingScriptDocument::Compile(UClingScriptBlueprint& Asset, FString& Error)
{
	if (!Asset.CanCompileMethods(Error)) return false;
	FClingScriptDocument Doc;
	if (!Asset.bNativeMethod || !Parse(Asset, Read(Asset), Doc, Error)) return false;

	FClingMethodProgram Program;
	TArray<FClingMethodSignature> Functions;
	if (!ClingScriptDocument::MakeProgram(Doc, Asset, Program, Functions, Error)) return false;
	const int32 ExistingCount = Asset.NewVariables.Num();

	bool bChangesGraphs = false;
	if (!ClingScriptMethodEditor::CheckGraphs(Asset, Functions, Error, &bChangesGraphs)) return false;

	// No graph, GUID, CDO or entry changes if C++ compilation/linking fails.
	FClingMethodBinding Candidate;
	if (!Asset.PrepareMethods(Program, Candidate, Error)) return false;

	const bool bWasAbstract = Asset.bGenerateAbstractClass;
	const bool bWasBlueprintable = Asset.bScriptBlueprintable;
	const FName OldPlacement = Asset.ScriptPlacement;
	const FString OldDisplayName = Asset.BlueprintDisplayName;
	const FString OldToolTip = Asset.BlueprintDescription;
	// Older assets may have settings supplied by UE or by another editor.
	// Removing an option clears it only if the accepted source owned it.
	if ((bWasAbstract && !Doc.bAbstract) || (!OldDisplayName.IsEmpty() && Doc.DisplayName.IsEmpty()) ||
		(!OldToolTip.IsEmpty() && Doc.ToolTip.IsEmpty()))
	{
		FClingScriptDocument Accepted;
		FString Ignored;
		if (!Asset.MethodDocument.IsEmpty()) Parse(Asset, Asset.MethodDocument, Accepted, Ignored);
		if (!Accepted.bAbstract && bWasAbstract) Doc.bAbstract = true;
		if (Accepted.DisplayName.IsEmpty() && Doc.DisplayName.IsEmpty()) Doc.DisplayName = OldDisplayName;
		if (Accepted.ToolTip.IsEmpty() && Doc.ToolTip.IsEmpty()) Doc.ToolTip = OldToolTip;
	}
	const bool bChangesClass = bWasAbstract != Doc.bAbstract || bWasBlueprintable != Doc.bBlueprintable ||
		OldPlacement != Doc.Placement || !OldDisplayName.Equals(Doc.DisplayName, ESearchCase::CaseSensitive) ||
		!OldToolTip.Equals(Doc.ToolTip, ESearchCase::CaseSensitive);
	FScopedTransaction Edit(ClingScriptDocument::EditContext(bChangesClass || bChangesGraphs || ExistingCount != Program.Fields.Num()),
		INVTEXT("Compile Script Blueprint"), &Asset, Asset.bHasMethodDraft);
	TArray<FName> Added;
	ClingScriptMethodEditor::FGraphEdits GraphEdits;
	TMap<FName, FClingScriptDefault> Previous;
	bool bPublished = false;
	ON_SCOPE_EXIT
	{
		if (!bPublished)
		{
			if (bChangesClass)
			{
				Asset.bGenerateAbstractClass = bWasAbstract;
				Asset.bScriptBlueprintable = bWasBlueprintable;
				Asset.ScriptPlacement = OldPlacement;
				Asset.BlueprintDisplayName = OldDisplayName;
				Asset.BlueprintDescription = OldToolTip;
			}
			GraphEdits.Restore(Asset);
			if (!Added.IsEmpty()) FBlueprintEditorUtils::BulkRemoveMemberVariables(&Asset, Added);
			if (bChangesClass || GraphEdits.Changed() || !Added.IsEmpty()) FKismetEditorUtilities::CompileBlueprint(&Asset);
			for (const auto& Pair : Previous)
				Pair.Value.Write(Asset, Pair.Key, Doc.Find(Pair.Key.ToString())->Type);
			Edit.Cancel();
		}
	};

	// PrepareMethods has succeeded. Apply class options in the same transaction
	// as the graphs, including a class-only edit with no signature changes.
	if (bChangesClass)
	{
		Asset.Modify();
		Asset.bGenerateAbstractClass = Doc.bAbstract;
		Asset.bScriptBlueprintable = Doc.bBlueprintable;
		Asset.ScriptPlacement = Doc.Placement;
		Asset.BlueprintDisplayName = Doc.DisplayName;
		Asset.BlueprintDescription = Doc.ToolTip;
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&Asset);
	}
	for (int32 Index = ExistingCount; Index < Program.Fields.Num(); ++Index)
	{
		const auto& Field = Program.Fields[Index];
		if (!ClingScriptMethodEditor::AddField(Asset, Field.Key, Field.Value, Error)) return false;
		Added.Add(FName(*Field.Key));
	}
	if (!ClingScriptMethodEditor::EnsureGraphs(Asset, Functions, GraphEdits, Error)) return false;
	for (const FMember& Member : Doc.Members)
	{
		if (Member.bMethod || !FClingScriptDefault::HasLiteral(Member.Type)) continue;
		const FName Name(*Member.Name);
		FClingScriptDefault Initial, Old;
		if ((Member.bHasInitializer && !Initial.Parse(Member.Type, Doc.Content(Member))) || !Old.Read(Asset, Name, Member.Type))
		{
			Error = TEXT("Cannot apply the default for ") + Member.Name;
			return false;
		}
		if (Initial.Literal(Member.Type).Equals(Old.Literal(Member.Type), ESearchCase::CaseSensitive)) continue;
		if (Previous.IsEmpty()) Asset.GeneratedClass->GetDefaultObject()->Modify();
		if (!Added.Contains(Name)) Previous.Add(Name, Old);
		if (!Initial.Write(Asset, Name, Member.Type))
		{
			Error = TEXT("Default no longer matches the Blueprint property ") + Member.Name;
			return false;
		}
	}
	const bool bSameDocument = Asset.MethodRevision.IsValid() && Asset.MethodDocument.Equals(Doc.Text, ESearchCase::CaseSensitive);
	const FGuid Revision = bSameDocument ? Asset.MethodRevision : FGuid::NewGuid();
	Candidate.Revision = Revision;
	if (!Asset.PublishMethods(MoveTemp(Candidate), Error)) return false;
	GraphEdits.CommitRemovals(Asset);
	bPublished = true;
	const FString Published = FClingScriptCatalog::Describe(ClingScriptDocument::Interface(Doc, Asset));
	if (Asset.bHasMethodDraft || !bSameDocument || !Asset.PublishedScriptAPI.Equals(Published, ESearchCase::CaseSensitive))
	{
		Asset.Modify();
		Asset.MethodRevision = Revision;
		const auto* Legacy = Doc.Find(TEXT("Evaluate"));
		Asset.SourceCode = Legacy && Legacy->bMethod && Legacy->IsLegacy() ? Doc.Content(*Legacy) : FString();
		Asset.MethodDocument = MoveTemp(Doc.Text);
		Asset.PublishedScriptAPI = Published;
		Asset.bHasMethodDraft = false;
		Asset.MethodDraft.Reset();
		Asset.MarkPackageDirty();
	}
	ClingScriptDocument::ExportInterface(Doc, Asset);
	ClingScriptDocument::Remember(Asset);
	FClingScriptCatalog::Invalidate();
	return true;
}
