#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingNativePropertyPanel.h"
#include "Asset/ClingTypedScriptEditor.h"
#include "Asset/ClingViewTestUtils.h"
#include "Asset/SClingScriptViews.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptBlueprint.h"
#include "Editor.h"
#include "EdGraph/EdGraph.h"
#include "GameFramework/Pawn.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptWorkflowTest, "UECling.ScriptBlueprint.MemberWorkflow",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptWorkflowTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")) &&
		!FParse::Param(FCommandLine::Get(), TEXT("ClingWorkflowWithFiles"))) return true;
	FString Reload;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingWorkflowReload="), Reload))
	{
		if (!FApp::IsUnattended() || !Reload.StartsWith(TEXT("/Game/BP_MethodWorkflow_"))) return false;
		TStrongObjectPtr<UClingScriptBlueprint> Loaded(LoadObject<UClingScriptBlueprint>(nullptr, *Reload));
		if (!TestNotNull(TEXT("Reopen the saved Script Blueprint"), Loaded.Get())) return false;
		auto Reopened = SNew(SClingScriptViews, Loaded.Get());
		int32 Value = 0;
		return TestTrue(TEXT("Restored Pawn parent, surviving method, unpublished draft and removed graph"),
			!Reopened->bError && Loaded->GeneratedClass && Loaded->GeneratedClass->GetSuperClass() == APawn::StaticClass() &&
			Loaded->MethodDocument.Contains(TEXT("*/ APawn")) && Loaded->bHasMethodDraft && Loaded->MethodDraft.Contains(TEXT("Value + 100")) &&
			!Loaded->MethodDocument.Contains(TEXT("Score(")) && !Loaded->GeneratedClass->FindFunctionByName(TEXT("Score")) &&
			Loaded->GeneratedClass->FindFunctionByName(TEXT("Extra")) &&
			Loaded->InvokeNamedMethod(Loaded->GeneratedClass->GetDefaultObject(), TEXT("Extra"), 7, Value) && Value == 16);
	}
	const bool bSave = FApp::IsUnattended() && FParse::Param(FCommandLine::Get(), TEXT("ClingWorkflowSave"));
	const FString AssetName = TEXT("BP_MethodWorkflow_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12);
	const FString Package = TEXT("/Game/") + AssetName;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		bSave ? CreatePackage(*Package) : GetTransientPackage(), FName(*AssetName),
		bSave ? RF_Public | RF_Standalone | RF_Transactional : RF_Transient | RF_Transactional, nullptr, GWarn)));
	if (!TestNotNull(TEXT("Script Blueprint"), BP.Get())) return false;
	const FString Source = TEXT(
		"#include \"CoreMinimal.h\"\n\nUCLASS()\nclass AScript : public /* keep AActor */ AActor\n{\n\tGENERATED_BODY()\npublic:\n"
		"\tint32 Helper(int32 X) { return X * 3; }\n"
		"\tUFUNCTION(BlueprintCallable)\n\tint32 Score(int32 Value) { return Helper(Value); }\n"
		"\t// Other AActor method\n"
		"\tUFUNCTION(BlueprintCallable)\n\tint32 Extra(int32 Value) { return Value + 8; }\n};\n");
	FClingScriptDocument::SetDraft(*BP, Source);
	auto V = SNew(SClingScriptViews, BP.Get());
	auto Compile = [&]
	{
		V->Compile();
		if (V->bError) AddError(V->Status.ToString());
		return !V->bError && !BP->bHasMethodDraft;
	};
	auto Invoke = [&](FName Name, int32 Expected)
	{
		int32 Actual = 0;
		return BP->InvokeNamedMethod(BP->GeneratedClass->GetDefaultObject(), Name, 7, Actual) && Actual == Expected;
	};
	auto Select = [&](const TCHAR* Name)
	{
		V->Selected = Name;
		V->SelectInTree();
		V->ShowSelection();
		return TestTrue(TEXT("Member menu is available for the selected method"), V->CanRemoveSelection() && V->OpenMemberMenu().IsValid());
	};
	const FString Preview = V->CompilerHint.ToString();
	if (!Compile() || !Select(TEXT("Score")) || !TestTrue(TEXT("Initial function runs"), Invoke(TEXT("Score"), 21))) return false;
	// A native Editor request has no resolved module count until the first
	// compile. Its preview identifies the source and the result gives the count.
	const bool bNativePreview = Preview.Contains(TEXT("PCM · Editor"));
	TestTrue(TEXT("Compile tooltip predicts the method environment"),
		bNativePreview ? BP->GetCompilerLabel().StartsWith(TEXT("PCM × ")) &&
			BP->GetCompilerDetail().Contains(TEXT("independently prepared native Editor PCM"))
			: Preview.Contains(BP->GetCompilerLabel()));
	TestTrue(TEXT("Updated tooltip shows the actual build"), V->CompilerHint.ToString().Contains(BP->GetCompilerLabel()));
	FString Expected;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingExpectedCodeView="), Expected))
	{
		const auto Editor = V->ActiveEditor();
		if (!TestTrue(TEXT("Status describes the actual method editor"), Editor && !Editor->GetProviderDetail().IsEmpty() &&
			Editor->GetProviderLabel().ToString().StartsWith(Expected == TEXT("hosted") ? TEXT("UECppEditor") : TEXT("Basic editor")))) return false;
		AddInfo(Editor->GetProviderDetail().ToString());
	}
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingExpectedCompiler="), Expected))
		TestTrue(TEXT("Status identifies the selected compiler"), BP->GetCompilerLabel().StartsWith(Expected));
	AddInfo(BP->GetCompilerLabel() + TEXT(" ") + BP->GetCompilerDetail());
	TestFalse(TEXT("Compiler selection has a reason"), BP->GetCompilerDetail().IsEmpty());
	FString Screens;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Screens))
	{
		auto Window = SNew(SWindow).ClientSize(FVector2D(1340, 850))[V];
		FSlateApplication::Get().AddWindow(Window);
		TestTrue(TEXT("Function controls"), ClingViewTest::Capture(V, Screens, TEXT("MemberWorkflow.png")));
		Window->SetContent(SNullWidget::NullWidget);
		Window->RequestDestroyWindow();
	}
	if (!Select(TEXT("Helper"))) return false;
	V->DeleteMember(false);
	V->Compile();
	if (!TestTrue(TEXT("Removing an in-use C++ helper fails without losing the previous method"), V->bError &&
		BP->MethodDocument == Source && BP->bHasMethodDraft && Invoke(TEXT("Score"), 21))) return false;
	V->Revert();
	if (!Select(TEXT("Extra"))) return false;
	V->DeleteMember(false);
	const FString Removed = BP->MethodDraft;
	if (!TestTrue(TEXT("Delete only edits draft and preserves neighbours"), !Removed.Contains(TEXT("Extra(")) &&
		Removed.Contains(TEXT("// Other AActor method")) && Invoke(TEXT("Extra"), 15))) return false;
	const bool bUndo = FParse::Param(FCommandLine::Get(), TEXT("ClingViewTestUndo"));
	if (bUndo && !TestTrue(TEXT("Undo and redo draft deletion"), GEditor->UndoTransaction() && !BP->bHasMethodDraft &&
		GEditor->RedoTransaction() && BP->MethodDraft == Removed)) return false;
	if (!Compile() || !TestTrue(TEXT("Commit reflected removal, retain other functions"),
		!BP->GeneratedClass->FindFunctionByName(TEXT("Extra")) && !BP->SkeletonGeneratedClass->FindFunctionByName(TEXT("Extra")) &&
		Invoke(TEXT("Score"), 21))) return false;
	if (bUndo)
	{
		if (!TestTrue(TEXT("Undo publication"), GEditor->UndoTransaction())) return false;
		TestEqual(TEXT("Undo restores the accepted document"), BP->MethodDocument, Source);
		TestTrue(TEXT("Undo restores the graph"), BP->FunctionGraphs.ContainsByPredicate([](UEdGraph* G) { return G && G->GetFName() == TEXT("Extra"); }));
		TestNotNull(TEXT("Undo restores the reflected function"), BP->GeneratedClass->FindFunctionByName(TEXT("Extra")));
		TestTrue(TEXT("Undo restores invocation"), Invoke(TEXT("Extra"), 15));
		if (!TestTrue(TEXT("Redo publication"), GEditor->RedoTransaction())) return false;
		TestNull(TEXT("Redo removes the function again"), BP->GeneratedClass->FindFunctionByName(TEXT("Extra")));
	}
	FClingScriptDocument::SetDraft(*BP, Source);
	V->OpenDocument();
	if (!Compile() || !TestTrue(TEXT("Recreate a deleted function under its original name"), Invoke(TEXT("Extra"), 15))) return false;
	FString Error;
	FClingScriptDocument::SetDraft(*BP, Source.Replace(TEXT("Extra("), TEXT("Controller(")));
	if (!TestTrue(TEXT("Reject a pending declaration that shadows the new base"),
		!FClingScriptDocument::Reparent(*BP, APawn::StaticClass(), Error) && Error.Contains(TEXT("Controller")) &&
		BP->ParentClass == AActor::StaticClass() && BP->MethodDocument == Source)) return false;
	const FString Draft = Source.Replace(TEXT("Value + 8"), TEXT("Value + 9"));
	FClingScriptDocument::SetDraft(*BP, Draft);
	if (!TestFalse(TEXT("Actor cannot become a non-Actor asset"), FClingScriptDocument::Reparent(*BP, UObject::StaticClass(), Error))) return false;
	if (!FClingScriptDocument::Reparent(*BP, APawn::StaticClass(), Error)) { AddError(Error); return false; }
	V->OpenDocument();
	auto CheckParent = [&](UClass* Parent, const TCHAR* Token)
	{
		return BP->ParentClass == Parent && BP->GeneratedClass->GetSuperClass() == Parent &&
			BP->SkeletonGeneratedClass->GetSuperClass() == Parent && BP->GeneratedClass->GetDefaultObject()->IsA(Parent) &&
			BP->MethodDocument == Source.Replace(TEXT("*/ AActor"), Token) && BP->bHasMethodDraft &&
			BP->MethodDraft == Draft.Replace(TEXT("*/ AActor"), Token) && Invoke(TEXT("Extra"), 15);
	};
	if (!TestTrue(TEXT("New parent, exact source token, old implementation still active"), CheckParent(APawn::StaticClass(), TEXT("*/ APawn")))) return false;
	if (bUndo && !TestTrue(TEXT("Undo and redo the base class and both documents"),
		GEditor->UndoTransaction() && CheckParent(AActor::StaticClass(), TEXT("*/ AActor")) &&
		GEditor->RedoTransaction() && CheckParent(APawn::StaticClass(), TEXT("*/ APawn")))) return false;
	if (!Compile() || !TestTrue(TEXT("Compile draft under new parent"), Invoke(TEXT("Extra"), 16))) return false;
	if (bSave)
	{
		if (!Select(TEXT("Score"))) return false;
		V->DeleteMember(false);
		if (!Compile()) return false;
		FClingScriptDocument::SetDraft(*BP, BP->MethodDocument.Replace(TEXT("Value + 9"), TEXT("Value + 100")));
		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Public | RF_Standalone;
		const FString File = FPackageName::LongPackageNameToFilename(Package, FPackageName::GetAssetPackageExtension());
		if (!TestTrue(TEXT("Save changed parent, removed function and draft"), UPackage::SavePackage(BP->GetOutermost(), BP.Get(), *File, Args))) return false;
		UE_LOG(LogTemp, Display, TEXT("ClingWorkflow fixture=%s"), *BP->GetPathName());
		return true;
	}
	for (const TCHAR* Name : {TEXT("Helper"), TEXT("Score"), TEXT("Extra")})
	{
		if (!Select(Name)) return false;
		V->DeleteMember(false);
	}
	if (!Compile() || !TestTrue(TEXT("Data-only after deleting last method"), V->Doc.Members.IsEmpty() &&
		!BP->GeneratedClass->FindFunctionByName(TEXT("Score")) && !BP->GeneratedClass->FindFunctionByName(TEXT("Extra")) &&
		BP->HasCompiledMethod() && BP->NativeScriptHeader.IsEmpty())) return false;
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingFileReparentTest, "UECling.ScriptBlueprint.FileParent",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingFileReparentTest::RunTest(const FString&)
{
	FString From, To;
	if (!FApp::IsUnattended() || !FParse::Value(FCommandLine::Get(), TEXT("ClingParentFrom="), From) ||
		!FParse::Value(FCommandLine::Get(), TEXT("ClingParentTo="), To)) return true;
	const double Deadline = FPlatformTime::Seconds() + 300;
	AddCommand(new FFunctionLatentCommand([this, From, To, Deadline]
	{
		const auto Status = ClingFileScripts::GetStatus();
		if (Status.Phase != TEXT("active"))
		{
			if (FPlatformTime::Seconds() < Deadline && (Status.Phase == TEXT("queued") || Status.Phase == TEXT("building"))) return false;
			AddError(Status.Phase + TEXT(" ") + Status.Message);
			return true;
		}
		UClass* First = ClingFileScripts::FindLatestClass(From);
		UClass* Second = ClingFileScripts::FindLatestClass(To);
		FString A, B;
		if (!TestTrue(TEXT("Two compiled native Actor scripts"), First && Second && First != Second &&
			UClingScriptBlueprintFactory::ResolveNativeHeader(*First, A) && UClingScriptBlueprintFactory::ResolveNativeHeader(*Second, B) &&
			!A.IsEmpty() && !B.IsEmpty() && A != B)) return true;
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = First;
		TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
			UClingScriptBlueprint::StaticClass(), GetTransientPackage(),
			MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), TEXT("BP_ReparentConfig")),
			RF_Transactional | RF_Transient, nullptr, GWarn)));
		if (!TestTrue(TEXT("Native configuration child"), BP && FClingActorScriptEditor::Supports(*BP))) return true;
		auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
		if (!TestTrue(TEXT("Open component editor"), Editors->OpenEditorForAsset(BP.Get()))) return true;
		ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(BP.Get()); };
		auto* Host = Editors->FindEditorForAsset(BP.Get(), false);
		if (!TestTrue(TEXT("Actor editor"), Host && Host->GetEditorName() == TEXT("ClingActorScriptEditor"))) return true;
		auto* Toolkit = static_cast<FClingActorScriptEditor*>(Host);
		auto& Pane = Toolkit->GetSourcePane();
		auto Fields = Pane.FieldPanel.Pin();
		if (!Fields) Fields = StaticCastSharedRef<SClingNativePropertyPanel>(Pane.CreatePropertyView(FSimpleDelegate()));
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingExpectFileHost")))
			TestTrue(TEXT("Shared C++ uses UECppEditor"), Pane.CppEditor.IsValid());
		auto Matches = [&](UClass* Parent, const FString& Header)
		{
			return BP->ParentClass == Parent && BP->GeneratedClass->GetSuperClass() == Parent &&
				BP->SkeletonGeneratedClass->GetSuperClass() == Parent && BP->GeneratedClass->GetDefaultObject()->IsA(Parent) &&
				BP->NativeScriptHeader == Header && Pane.Sources.IsValidIndex(Pane.SelectedSource) &&
				Pane.Sources[Pane.SelectedSource].RelativePath == Header && Fields && Fields->ClassName == FString(Parent->GetPrefixCPP()) + Parent->GetName() &&
				Fields->Doc.Source == Pane.Sources[0].Text && Toolkit->GetSubobjectEditor().IsValid() &&
				Toolkit->GetSubobjectViewport().IsValid() && !Toolkit->IsInAScriptingMode();
		};
		if (!TestTrue(TEXT("Initial source, viewport and tree"), Matches(First, A))) return true;
		FString Error;
		Fields->bFormChanged = true;
		TestTrue(TEXT("Never drop unapplied field edits"), !Pane.ApplyParent(Second, Error) && Matches(First, A));
		Fields->bFormChanged = false;
		Pane.Sources[0].Text += TEXT("\n// pending edit");
		TestTrue(TEXT("Never discard unsaved shared sources"), !Pane.ApplyParent(Second, Error) && BP->ParentClass == First && Pane.HasSourceEdits());
		Pane.Sources[0].Text = Pane.Sources[0].SavedText;
		TestTrue(TEXT("Cannot turn the configuration into an inline asset"), !Pane.ApplyParent(AActor::StaticClass(), Error) && Matches(First, A));
		if (!Pane.ApplyParent(Second, Error)) { AddError(Error); return true; }
		TestTrue(TEXT("Rebind class and shared files"), Matches(Second, B));
		TestTrue(TEXT("Undo file parent"), GEditor->UndoTransaction() && Matches(First, A));
		TestTrue(TEXT("Redo file parent"), GEditor->RedoTransaction() && Matches(Second, B));
		AddInfo(From + TEXT(" -> ") + To + TEXT(" | ") + A + TEXT(" -> ") + B);
		return true;
	}));
	return true;
}
#endif
