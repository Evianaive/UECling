#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptDefaults.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "ClingScriptBlueprint.h"
#include "EdGraph/EdGraph.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/ScopeExit.h"
#include "ScopedTransaction.h"

void FClingScriptDocument::SetDraft(UClingScriptBlueprint& Asset, const FString& Text)
{
	if (Asset.bHasMethodDraft && Asset.MethodDraft == Text) return;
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

bool FClingScriptDocument::Compile(UClingScriptBlueprint& Asset, FString& Error)
{
	check(IsInGameThread());
	FClingScriptDocument Doc;
	if (!Asset.bNativeMethod || !Parse(Asset, Read(Asset), Doc, Error)) return false;

	FClingMethodProgram Program;
	Program.Includes = Doc.Includes;
	TArray<FName> Functions;
	// Preserve the published layout even when the user reorders the text.
	for (const auto& Var : Asset.NewVariables)
	{
		const FMember* Field = Doc.Find(Var.VarName.ToString());
		Program.Fields.Emplace(Field->Name, Field->Type);
	}
	const int32 ExistingCount = Program.Fields.Num();
	for (const FMember& Member : Doc.Members)
	{
		if (Member.bMethod)
		{
			Program.Methods.Add({Member.Name, Doc.Content(Member), Member.Line});
			Functions.Add(FName(*Member.Name));
		}
		else if (!Program.Fields.ContainsByPredicate([&](const auto& Pair) { return Pair.Key == Member.Name; }))
		{
			Program.Fields.Emplace(Member.Name, Member.Type);
		}
	}

	// No graph, GUID, CDO or entry changes if C++ compilation/linking fails.
	FClingMethodBinding Candidate;
	if (!Asset.PrepareMethods(Program, Candidate, Error)) return false;

	FScopedTransaction Edit(INVTEXT("Compile Script Blueprint"), Asset.bHasMethodDraft);
	TArray<FName> Added;
	const auto OriginalGraphs = Asset.FunctionGraphs;
	TMap<FName, FClingScriptDefault> Previous;
	bool bPublished = false;
	ON_SCOPE_EXIT
	{
		if (!bPublished)
		{
			TArray<UEdGraph*> NewGraphs;
			for (UEdGraph* G : Asset.FunctionGraphs) if (G && !OriginalGraphs.Contains(G)) NewGraphs.Add(G);
			if (!NewGraphs.IsEmpty()) FBlueprintEditorUtils::RemoveGraphs(&Asset, NewGraphs);
			if (!Added.IsEmpty()) FBlueprintEditorUtils::BulkRemoveMemberVariables(&Asset, Added);
			if (!NewGraphs.IsEmpty() || !Added.IsEmpty()) FKismetEditorUtilities::CompileBlueprint(&Asset);
			for (const auto& Pair : Previous)
				Pair.Value.Write(Asset, Pair.Key, Doc.Find(Pair.Key.ToString())->Type);
			Edit.Cancel();
		}
	};

	for (int32 Index = ExistingCount; Index < Program.Fields.Num(); ++Index)
	{
		const auto& Field = Program.Fields[Index];
		if (!ClingScriptMethodEditor::AddField(Asset, Field.Key, Field.Value, Error)) return false;
		Added.Add(FName(*Field.Key));
	}
	if (!ClingScriptMethodEditor::EnsureGraphs(Asset, Functions, Error)) return false;
	for (const FMember& Member : Doc.Members)
	{
		if (Member.bMethod) continue;
		const FName Name(*Member.Name);
		FClingScriptDefault Initial, Old;
		if ((Member.bHasInitializer && !Initial.Parse(Member.Type, Doc.Content(Member))) || !Old.Read(Asset, Name, Member.Type))
		{
			Error = TEXT("Cannot apply the default for ") + Member.Name;
			return false;
		}
		if (Initial.Literal(Member.Type) == Old.Literal(Member.Type)) continue;
		if (Previous.IsEmpty()) Asset.GeneratedClass->GetDefaultObject()->Modify();
		if (!Added.Contains(Name)) Previous.Add(Name, Old);
		if (!Initial.Write(Asset, Name, Member.Type))
		{
			Error = TEXT("Default no longer matches the Blueprint property ") + Member.Name;
			return false;
		}
	}
	const FGuid Revision = Asset.MethodDocument == Doc.Text ? Asset.MethodRevision : FGuid::NewGuid();
	Candidate.Revision = Revision;
	if (!Asset.PublishMethods(MoveTemp(Candidate), Error)) return false;
	bPublished = true;
	if (Asset.bHasMethodDraft || Asset.MethodDocument != Doc.Text)
	{
		Asset.Modify();
		Asset.MethodRevision = Revision;
		Asset.SourceCode = Doc.Content(*Doc.Find(TEXT("Evaluate")));
		Asset.MethodDocument = MoveTemp(Doc.Text);
		Asset.bHasMethodDraft = false;
		Asset.MethodDraft.Reset();
		Asset.MarkPackageDirty();
	}
	return true;
}
