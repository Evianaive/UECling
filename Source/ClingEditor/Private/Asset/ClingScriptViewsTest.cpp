#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDefaults.h"
#include "Asset/ClingScriptVariableDetails.h"
#include "Asset/SClingScriptViews.h"
#include "Asset/SClingMethodForm.h"
#include "Asset/ClingSignatureGraph.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "SKismetInspector.h"
#include "IDetailsView.h"
#include "Widgets/Views/STableViewBase.h"
#include "Types/ISlateMetaData.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "ClingScriptBlueprint.h"
#include "Editor.h"
#include "Engine/World.h"
#include "Asset/ClingViewTestUtils.h"
#include "GameFramework/Actor.h"
#include "ISinglePropertyView.h"
#include "PropertyHandle.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "PropertyHandle.h"
#include "SGraphActionMenu.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/SavePackage.h"
#include "UObject/Script.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"
#include "Widgets/Text/SMultiLineEditableText.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptViewsTest, "UECling.ScriptBlueprint.TwoViews",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptViewsTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest for an editor and external compiler round trip."));
		return true;
	}
	using EView = SClingScriptViews::EView;
	FString Reload, ScreenshotDir;
	const bool bReload = FParse::Value(FCommandLine::Get(), TEXT("ClingViewReload="), Reload);
	const bool bExample = FParse::Param(FCommandLine::Get(), TEXT("ClingViewExample"));
	const bool bSave = !bReload && (bExample || FParse::Param(FCommandLine::Get(), TEXT("ClingViewSave")));
	const bool bScreenshot = FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), ScreenshotDir);
	const FString Name = (bExample ? TEXT("BP_CombatRules_") : TEXT("BP_ScriptViews_")) + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12);
	const FString PackageName = TEXT("/Game/") + Name;
	UClingScriptBlueprint* BP = nullptr;
	if (bReload) BP = LoadObject<UClingScriptBlueprint>(nullptr, *Reload);
	else
	{
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			bSave ? CreatePackage(*PackageName) : GetTransientPackage(), FName(*Name),
			bSave ? RF_Public | RF_Standalone | RF_Transactional : RF_Transient | RF_Transactional, nullptr, GWarn));
	}
	if (!TestNotNull(TEXT("Blueprint fixture"), BP)) return false;
	// The asset contains text only. Opening the source tab can already rebind
	// its last accepted revision, so check the bare package before opening it.
	if (bReload && !TestFalse(TEXT("No executable method is deserialized with the package"), BP->HasCompiledMethod())) return false;
	if (!bReload)
	{
		// Exercise the original Evaluate-only asset projection and its undo history.
		BP->MethodDocument.Reset();
		BP->SourceCode = TEXT("return Value * 2;");
	}
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!TestTrue(TEXT("Open Script Blueprint"), Editors->OpenEditorForAsset(BP))) return false;
	ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(BP); };
	auto* Instance = Editors->FindEditorForAsset(BP, false);
	if (!TestTrue(TEXT("Script toolkit"), Instance && Instance->GetEditorName() == TEXT("ClingActorScriptEditor"))) return false;
	auto Views = static_cast<FClingActorScriptEditor*>(Instance)->OpenInlineSource();
	if (!TestTrue(TEXT("Slate two-view panel"), Views.IsValid())) return false;
	FString ExpectedView;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingExpectedCodeView="), ExpectedView) && Views->Code)
	{
		const bool bHosted = Views->Code->GetHosted().IsValid();
		AddInfo(bHosted ? TEXT("Member or document editor uses UECppEditor.Fragment.v1") : TEXT("Member or document editor uses basic Slate"));
		if (!TestEqual(TEXT("Member or document editor provider"), bHosted, ExpectedView == TEXT("hosted"))) return false;
	}
	const auto Check = [&](const TCHAR* Label, bool bOk)
	{
		if (TestTrue(Label, bOk)) return true;
		AddError(Views->Status.ToString());
		return false;
	};
	const auto Capture = [&](const TCHAR* File)
	{
		return !bScreenshot || ClingViewTest::Capture(Views.ToSharedRef(), ScreenshotDir, File);
	};
	const auto Select = [&](const TCHAR* Member)
	{
		return Check(Member, Views->Tree && Views->Tree->SelectItemByName(FName(Member), ESelectInfo::OnMouseClick) &&
			Views->Selected == Member);
	};
	const auto Add = [&](int32 Section, const TCHAR* Member)
	{
		Views->BeginAdd(Section);
		if (!Views->NewName) return false;
		if (Section == SClingScriptViews::Functions)
		{
			if (!Views->MethodForm) return false;
			Views->MethodForm->SetReturn(TEXT("int32"));
			Views->MethodForm->AddParameter({TEXT("int32"), TEXT("Value")});
		}
		Views->NewName->SetText(FText::FromString(Member));
		Views->AddMember();
		return Check(Member, Views->Selected == Member && Views->Doc.Find(Member));
	};
	const FString FirstBody = TEXT("\t\t// Combine the hit and the instance bonus.\n\t\treturn ApplyBonus(Value) + Score;");
	const FString Bonus = TEXT("\t\treturn Value * 2;");
	const FString Updated = TEXT("\t\treturn Value * 3;");
	const FString Broken = TEXT("/* unfinished draft");
	if (!bReload)
	{
		if (!Check(TEXT("Initial member view"), Views->View == EView::Members && Views->Code && Views->Tree)) return false;
		Views->SwitchTo(EView::Text);
		Views->SwitchTo(EView::Members);
		TestFalse(TEXT("Browsing is not editing"), BP->bHasMethodDraft);
		// Keep undo tests isolated to the just-created transaction in an
		// unattended test project, never the interactive user's previous edits.
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingViewTestUndo")) && !bSave && FApp::IsUnattended())
		{
			Views->Code->SetText(FText::FromString(TEXT("return Value;")));
			Views->Code->SetText(FText::FromString(TEXT("return Value + 9;")));
			Views->SwitchTo(EView::Text);
			if (!Check(TEXT("Undo grouped edit across views"), BP->bHasMethodDraft && GEditor->UndoTransaction() &&
				!BP->bHasMethodDraft && Views->Code->GetText().ToString().Contains(BP->SourceCode))) return false;
			if (!Check(TEXT("Redo grouped edit across views"), GEditor->RedoTransaction() && BP->bHasMethodDraft &&
				Views->Code->GetText().ToString().Contains(TEXT("return Value + 9;")))) return false;
			Views->Revert();
			if (!Check(TEXT("Undo draft discard"), !BP->bHasMethodDraft && GEditor->UndoTransaction() &&
				BP->bHasMethodDraft && Views->Code->GetText().ToString().Contains(TEXT("return Value + 9;")))) return false;
			if (!Check(TEXT("Redo draft discard"), GEditor->RedoTransaction() && !BP->bHasMethodDraft)) return false;
			Views->SwitchTo(EView::Members);
		}
		if (!Add(SClingScriptViews::Variables, TEXT("Score")) || !Check(TEXT("New field omits the initializer"),
			!Views->PropertyView && Views->VariableDetails.IsValid() && BP->MethodDraft.Contains(TEXT("int32 Score;")))) return false;
		if (!Check(TEXT("Explicitly enable zero"), Views->VariableDetails.Pin()->SetInitializer(true) &&
			BP->MethodDraft.Contains(TEXT("int32 Score = 0;")))) return false;
		Views->ShowSelection();
		if (!Check(TEXT("Native number widget"), Views->PropertyView.IsValid())) return false;
		if (!Check(TEXT("Change draft through native number widget"),
			Views->PropertyView->GetPropertyHandle()->SetValue(int32(7)) == FPropertyAccess::Success && Views->DefaultLiteral == TEXT("7"))) return false;
		if (!Add(SClingScriptViews::Functions, TEXT("ApplyBonus")) || !Views->Code) return false;
		Views->Code->SetText(FText::FromString(Bonus));
		if (!Select(TEXT("Evaluate")) || !Views->Code) return false;
		Views->Code->SetText(FText::FromString(FirstBody));
		Views->SwitchTo(EView::Text);
		if (!ExpectedView.IsEmpty() && !TestEqual(TEXT("Full source editor provider"), Views->Code->GetHosted().IsValid(),
			ExpectedView == TEXT("hosted"))) return false;
		const FString Text = Views->Code->GetText().ToString();
		if (!Check(TEXT("Exact in-place body and default"), Text.Contains(FirstBody) && Text.Contains(Bonus) && Text.Contains(TEXT("int32 Score = 7;")))) return false;
		const FString Extra = TEXT("\tint32 LocalScore = 99;\n\t// 命中提示和击飞偏移\n")
			TEXT("\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tFString HitLabel = TEXT(\"Hit\");\n\n")
			TEXT("\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tFVector LaunchOffset = FVector(10, 0, 2);\n\n");
		const FString Full = TEXT("// Combat rules\n") + Text.Replace(TEXT("public:\n"), *(TEXT("public:\n") + Extra));
		Views->Code->SetText(FText::FromString(Full));
		Views->SwitchTo(EView::Members);
		if (!Check(TEXT("Source to members"), Views->View == EView::Members && Views->Doc.Members.Num() == 6)) return false;
		if (!Select(TEXT("LocalScore")) || !Check(TEXT("A C++ instance field has no Blueprint default widget"),
			Views->Doc.Find(TEXT("LocalScore"))->bCppField && !Views->PropertyView && !Views->DefaultEditor && !Views->Code)) return false;
		if (!Select(TEXT("Score")) || !Check(TEXT("Number widget restored"), Views->PropertyView.IsValid())) return false;
		TestEqual(TEXT("Edited literal"), Views->DefaultLiteral, FString(TEXT("7")));
		if (!Select(TEXT("Evaluate"))) return false;
		Views->JumpTo(1, 6);
		Views->SwitchTo(EView::Text);
		const FTextLocation Whole = Views->Code->GetCursorLocation();
		TestEqual(TEXT("Projected row"), Whole.GetLineIndex(), Views->Doc.Find(TEXT("Evaluate"))->Line);
		TestEqual(TEXT("Projected column"), Whole.GetOffset(), 6);
		TestEqual(TEXT("Round trip preserves comments and whitespace"), Views->Code->GetText().ToString(), Full);
		Views->SwitchTo(EView::Members);
		TestEqual(TEXT("Selected by cursor"), Views->Selected, FString(TEXT("Evaluate")));
		TestEqual(TEXT("Restored row"), Views->Code->GetCursorLocation().GetLineIndex(), 1);
		TestEqual(TEXT("Restored column"), Views->Code->GetCursorLocation().GetOffset(), 6);
		Views->SwitchTo(EView::Text);
		Views->JumpTo(Views->Doc.Find(TEXT("ApplyBonus"))->DeclarationLine - 1, 1);
		Views->SwitchTo(EView::Members);
		if (!Check(TEXT("Resolve function from annotation line"), Views->Selected == TEXT("ApplyBonus"))) return false;
		Views->SwitchTo(EView::Text);
		Views->bFinding = true;
		Views->UpdateSearch(FText::FromString(TEXT("ApplyBonus")));
		TestEqual(TEXT("Find declaration and call"), Views->Code->GetTextWidget()->GetNumSearchResults(), 2);
		Views->bFinding = false;
		TestTrue(TEXT("No K2 fields or native code on switch"), BP->NewVariables.IsEmpty() && !BP->HasCompiledMethod());
		Views->Code->SetText(FText::FromString(Full + Broken));
		Views->SwitchTo(EView::Members);
		TestTrue(TEXT("Malformed declaration stays in source"), Views->View == EView::Text && Views->bError && BP->MethodDraft == Full + Broken);
		Views->Code->SetText(FText::FromString(Full));
		Views->SwitchTo(EView::Members);
		if (!Select(TEXT("LaunchOffset")) || !Check(TEXT("Native vector widget"), Views->PropertyView.IsValid())) return false;
		auto Z = Views->PropertyView->GetPropertyHandle()->GetChildHandle(TEXT("Z"));
		if (!Check(TEXT("Use vector child handle"), Z && Z->SetValue(2.5) == FPropertyAccess::Success &&
			BP->MethodDraft == Full.Replace(TEXT("FVector(10, 0, 2)"), TEXT("FVector(10, 0, 2.5)")))) return false;
		if (!Select(TEXT("Evaluate"))) return false;
	}
	else
	{
		if (bExample)
		{
			if (!Check(TEXT("Reopen completed example in member mode"), !BP->bHasMethodDraft && Views->View == EView::Members)) return false;
		}
		else if (!Check(TEXT("Recovered unfinished text after restart"), BP->bHasMethodDraft && BP->MethodDraft == BP->MethodDocument + Broken &&
			Views->View == EView::Text && Views->Code && Views->Code->GetText().ToString() == BP->MethodDraft)) return false;
		const auto* Restored = Cast<UClingScriptBlueprintGeneratedClass>(BP->GeneratedClass);
		if (!Check(TEXT("Opening the asset restores the accepted code and C++ constructor, not the unfinished draft"),
			BP->HasCompiledMethod() && Restored && Restored->GetCppLayout() && Restored->UsesLayout(*Restored->GetCppLayout()))) return false;
		TestTrue(TEXT("Last valid text intact"), BP->MethodDocument.Contains(Updated) && BP->MethodDocument.Contains(TEXT("// ")));
		Views->Revert();
		Views->SwitchTo(EView::Members);
		if (!Select(TEXT("ApplyBonus")) || !Views->Code) return false;
		TestEqual(TEXT("Last accepted method after restore"), Views->Code->GetText().ToString(), Updated);
	}
	Views->Compile();
	if (!Check(TEXT("Compiled both methods"), !Views->bError && BP->HasCompiledMethod() && !BP->bHasMethodDraft && BP->NewVariables.Num() == 3)) return false;
	if (!Select(TEXT("Evaluate"))) return false;
	TestTrue(TEXT("Member screenshot"), Capture(TEXT("members.png")));
	if (bScreenshot)
	{
		if (!Select(TEXT("LaunchOffset"))) return false;
		TestTrue(TEXT("Variable screenshot"), Capture(TEXT("variable.png")));
		if (!Select(TEXT("Evaluate"))) return false;
	}
	Views->SwitchTo(EView::Text);
	TestTrue(TEXT("Source screenshot"), Capture(TEXT("source.png")));
	Views->SwitchTo(EView::Members);
	if (!Check(TEXT("Published document still parses"), Views->View == EView::Members)) return false;
	const auto* Score = FindFProperty<FIntProperty>(BP->GeneratedClass, TEXT("Score"));
	const auto* Label = FindFProperty<FStrProperty>(BP->GeneratedClass, TEXT("HitLabel"));
	const auto* Offset = FindFProperty<FStructProperty>(BP->GeneratedClass, TEXT("LaunchOffset"));
	if (!Check(TEXT("Three real Blueprint properties"), Score && Label && Offset && Offset->Struct == TBaseStructure<FVector>::Get())) return false;
	UWorld* World = GEditor->GetEditorWorldContext().World();
	FActorSpawnParameters Spawn;
	Spawn.ObjectFlags = RF_Transient;
	Spawn.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	AActor* Actor = World->SpawnActor<AActor>(BP->GeneratedClass, Spawn);
	if (!TestNotNull(TEXT("Spawn with defaults"), Actor)) return false;
	ON_SCOPE_EXIT { if (IsValid(Actor)) Actor->Destroy(); };
	TestEqual(TEXT("int32 default on new actor"), Score->GetPropertyValue_InContainer(Actor), 7);
	TestEqual(TEXT("String default on new actor"), Label->GetPropertyValue_InContainer(Actor), FString(TEXT("Hit")));
	TestEqual(TEXT("Struct default on new actor"), *Offset->ContainerPtrToValuePtr<FVector>(Actor), FVector(10, 0, 2.5));
	const FGuid Guid = BP->NewVariables[0].VarGuid;
	const auto Graphs = BP->FunctionGraphs;
	auto* EvalFunction = Actor->FindFunction(TEXT("Evaluate"));
	auto* BonusFunction = Actor->FindFunction(TEXT("ApplyBonus"));
	if (!Check(TEXT("Two K2 forwarders"), EvalFunction && BonusFunction)) return false;
	auto Evaluate = TDelegate<int32(int32)>::CreateUFunction(Actor, TEXT("Evaluate"));
	auto Direct = TDelegate<int32(int32)>::CreateUFunction(Actor, TEXT("ApplyBonus"));
	const auto Call = [&](int32 Expected)
	{
		if (!Check(TEXT("Preserve original instance and both functions"), IsValid(Actor) &&
			Actor->FindFunction(TEXT("Evaluate")) == EvalFunction && Actor->FindFunction(TEXT("ApplyBonus")) == BonusFunction &&
			BP->FunctionGraphs == Graphs && Guid == BP->NewVariables[0].VarGuid)) return false;
		FEditorScriptExecutionGuard Guard;
		const int32 ViaBP = Direct.Execute(3);
		const int32 ViaCPP = Evaluate.Execute(3);
		UE_LOG(LogTemp, Display, TEXT("ClingViews reload=%d draft=%d field=%s bonus=%d evaluate=%d"), bReload, BP->bHasMethodDraft, *Guid.ToString(), ViaBP, ViaCPP);
		return TestEqual(TEXT("Blueprint calls second method"), ViaBP, Expected - 7) &&
			TestEqual(TEXT("Evaluate calls second method in C++"), ViaCPP, Expected);
	};
	if (!Call(bReload ? 16 : 13)) return false;
	if (bReload) return true;
	const FString Accepted = BP->MethodDocument;
	Views->SwitchTo(EView::Text);
	Views->Code->SetText(FText::FromString(Accepted.Replace(TEXT("int32 Score"), TEXT("float Score"))));
	Views->SwitchTo(EView::Members);
	if (!Check(TEXT("Block published type change"), Views->View == EView::Text && Views->bError)) return false;
	Views->Code->SetText(FText::FromString(Accepted.Replace(TEXT("int32 Score"), TEXT("int32 Renamed"))));
	Views->SwitchTo(EView::Members);
	if (!Check(TEXT("Block lossy rename"), Views->View == EView::Text && Views->bError)) return false;
	const FString BadCode = Accepted.Replace(*Bonus, TEXT("\t\treturn MissingOperand + ;"))
		.Replace(TEXT("public:\n"), TEXT("public:\n\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tint32 Temporary = 3;\n"));
	Views->Code->SetText(FText::FromString(BadCode));
	Views->Compile();
	if (!Check(TEXT("Worker failure leaves old schema, code and draft intact"), Views->bError && !Views->Status.IsEmpty() &&
		BP->MethodDocument == Accepted && BP->MethodDraft == BadCode && BP->NewVariables.Num() == 3)) return false;
	UE_LOG(LogTemp, Display, TEXT("ClingViews diagnostic line=%d column=%d"), Views->ErrorLine, Views->ErrorColumn);
	if (!Check(TEXT("Find the actual failing method line"), Views->ErrorLine == Views->Doc.Find(TEXT("ApplyBonus"))->Line)) return false;
	Views->GoToError();
	if (!Check(TEXT("Jump to failing source line"), Views->Code->GetCursorLocation().GetLineIndex() == Views->ErrorLine - 1)) return false;
	if (!Call(13)) return false;
	Views->Revert();
	Views->SwitchTo(EView::Members);
	if (!Select(TEXT("ApplyBonus"))) return false;
	Views->Code->SetText(FText::FromString(Updated));
	Views->Compile();
	if (!Check(TEXT("Recompile one body"), !Views->bError && BP->MethodDocument == Accepted.Replace(*Bonus, *Updated))) return false;
	if (!Call(16)) return false;
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingViewTestUndo")) && !bSave && FApp::IsUnattended())
	{
		if (!Check(TEXT("Undo a successful compile"), GEditor->UndoTransaction() && BP->MethodDocument == Accepted &&
			BP->bHasMethodDraft && BP->HasCompiledMethod())) return false;
		if (!Call(13)) return false;
		if (!Check(TEXT("Redo a successful compile"), GEditor->RedoTransaction() && BP->MethodDocument == Accepted.Replace(*Bonus, *Updated) &&
			!BP->bHasMethodDraft && BP->HasCompiledMethod())) return false;
		if (!Call(16)) return false;
	}
	if (!bExample)
	{
		Views->SwitchTo(EView::Text);
		Views->Code->SetText(FText::FromString(BP->MethodDocument + Broken));
	}
	if (bSave)
	{
		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Public | RF_Standalone;
		const FString File = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());
		if (!TestTrue(TEXT("Save real fixture with a pending draft"), UPackage::SavePackage(BP->GetOutermost(), BP, *File, Args))) return false;
		UE_LOG(LogTemp, Display, TEXT("ClingViews fixture=%s"), *BP->GetPathName());
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptFieldsTest, "UECling.ScriptBlueprint.Defaults",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptFieldsTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest to compile and verify the property defaults."));
		return true;
	}
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	const FName Name(*(TEXT("BP_Fields_") + FGuid::NewGuid().ToString(EGuidFormats::Digits)));
	TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), GetTransientPackage(), Name, RF_Transient | RF_Transactional, nullptr, GWarn)));
	if (!TestNotNull(TEXT("Blueprint fixture"), BP.Get())) return false;
	const TMap<FString, FString> Values = {
		{ TEXT("uint8"), TEXT("255") }, { TEXT("int64"), TEXT("9007199254740995") },
		{ TEXT("FText"), TEXT("FText::FromString(TEXT(\"Combat\"))") },
		{ TEXT("FColor"), TEXT("FColor(255, 1, 2, 128)") }, { TEXT("FVector2D"), TEXT("FVector2D(4, 6)") },
		{ TEXT("int32"), TEXT("-42") }, { TEXT("bool"), TEXT("true") },
		{ TEXT("float"), TEXT("0.75") }, { TEXT("double"), TEXT("-1.25") },
		{ TEXT("FName"), TEXT("FName(TEXT(\"Boss\"))") }, { TEXT("FString"), TEXT("TEXT(\"击中\\nHit\")") },
		{ TEXT("FVector"), TEXT("FVector(1, 2, 3)") }, { TEXT("FRotator"), TEXT("FRotator(4, 5, 6)") },
		{ TEXT("FLinearColor"), TEXT("FLinearColor(0.25, 0.5, 1, 1)") }
	};
	FClingScriptDocument Doc;
	FString Error;
	auto Parse = [&](const FString& Text)
	{
		if (FClingScriptDocument::Parse(*BP, Text, Doc, Error)) return true;
		AddError(Error);
		return false;
	};
	if (!Parse(TEXT("#include \"CoreMinimal.h\"\n") + FClingScriptDocument::Read(*BP))) return false;
	for (const auto& Pair : Values)
	{
		const FString Key = TEXT("Draft_") + Pair.Key;
		if (!Parse(Doc.AppendField(Pair.Key, Key)) || !Parse(Doc.Replace(*Doc.Find(Key), Pair.Value))) return false;
	}
	if (!Parse(Doc.Text.Replace(TEXT("UPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tint32 Draft_int32"),
		TEXT("UPROPERTY(BlueprintReadOnly, meta=(ClampMin=\"-100\", UIMax=50), EditDefaultsOnly)\n\tint32 Draft_int32")))) return false;
	if (!Parse(Doc.Text.Left(Doc.InsertAt) + TEXT(
		"\tUFUNCTION(BlueprintPure)\n"
		"\tint32 ReadDefaults(int32 Value) const { return Draft_bool && Draft_int64 == 9007199254740995LL\n"
		"\t\t&& Draft_FText.ToString() == TEXT(\"Combat\") && Draft_FVector2D.Y == 6\n"
		"\t\t? Value + Draft_FColor.A + Draft_uint8 : -1; }\n};\n"))) return false;
	FClingScriptDocument::SetDraft(*BP, Doc.Text);
	auto Views = SNew(SClingScriptViews, BP.Get());
	for (const auto& Pair : Values)
	{
		const FName Key(*(TEXT("Draft_") + Pair.Key));
		if (!TestTrue(*Pair.Key, Views->Tree && Views->Tree->SelectItemByName(Key, ESelectInfo::OnMouseClick) &&
			Views->PropertyView && Views->PropertyView->HasValidProperty() && Views->DefaultLiteral == Pair.Value)) return false;
		if (Pair.Key == TEXT("int32"))
		{
			const auto Handle = Views->PropertyView->GetPropertyHandle();
			TestTrue(TEXT("Default editor receives field limits"), Handle && Handle->GetMetaData(TEXT("ClampMin")) == TEXT("-100") &&
				Handle->GetMetaData(TEXT("UIMax")) == TEXT("50"));
		}
	}
	TestTrue(TEXT("Inspecting widgets leaves text and Blueprint alone"), BP->MethodDraft == Doc.Text && BP->NewVariables.IsEmpty());
	Views->Compile();
	if (Views->bError) { AddError(Views->Status.ToString()); return false; }
	TestEqual(TEXT("All literal properties installed"), BP->NewVariables.Num(), Values.Num());
	for (const auto& Pair : Values)
	{
		const FName Key(*(TEXT("Draft_") + Pair.Key));
		FClingScriptDefault Actual;
		if (!TestTrue(*Pair.Key, Actual.Read(*BP, Key, Pair.Key))) return false;
		TestEqual(*Pair.Key, Actual.Literal(Pair.Key), Pair.Value);
	}
	const auto VarGuids = BP->NewVariables;
	Views->SwitchTo(SClingScriptViews::EView::Text);
	// Reordering in the source must not reshuffle the reflected field addresses.
	const auto& A = Doc.Members[0];
	const auto& B = Doc.Members[1];
	const int32 Offset = Doc.Members[2].DeclarationOffset;
	const FString Reordered = Doc.Text.Left(A.DeclarationOffset) + Doc.Text.Mid(B.DeclarationOffset, Offset - B.DeclarationOffset) +
		Doc.Text.Mid(A.DeclarationOffset, B.DeclarationOffset - A.DeclarationOffset) + Doc.Text.Mid(Offset);
	Views->Code->SetText(FText::FromString(Reordered));
	Views->Compile();
	if (Views->bError) { AddError(Views->Status.ToString()); return false; }
	for (int32 I = 0; I < VarGuids.Num(); ++I)
		TestTrue(TEXT("Reordering source preserves GUID and field index"), VarGuids[I].VarGuid == BP->NewVariables[I].VarGuid);
	int32 Result = 0;
	TestTrue(TEXT("Worker reads reflected defaults through reordered members"),
		BP->InvokeNamedMethod(BP->GeneratedClass->GetDefaultObject(), TEXT("ReadDefaults"), 1, Result) && Result == 384);
	// A dispatcher has a signature and no editable default value.
	Views->SwitchTo(SClingScriptViews::EView::Text);
	if (!TestTrue(TEXT("Source editor"), Views->Code.IsValid())) return false;
	const FString WithEvent = Reordered.Replace(TEXT("UCLASS("),
		TEXT("DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnPoints, int32, Points);\nUCLASS("))
		.Replace(TEXT("public:\n"), TEXT("public:\n\tUPROPERTY(BlueprintAssignable) FOnPoints OnPoints;\n"));
	Views->Code->SetText(FText::FromString(WithEvent));
	Views->SwitchTo(SClingScriptViews::EView::Members);
	if (!TestTrue(TEXT("Dispatcher selected in My Blueprint"), Views->Tree &&
		Views->Tree->SelectItemByName(TEXT("OnPoints"), ESelectInfo::OnMouseClick) && Views->Selected == TEXT("OnPoints") &&
		!Views->PropertyView && Views->Doc.Text == WithEvent)) return false;
	UE_LOG(LogTemp, Display, TEXT("ClingViews defaults=%d native property controls, CDO values and reordered fields verified"), Values.Num());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingMethodKindsViewTest, "UECling.ScriptBlueprint.MethodKindsView",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingMethodKindsViewTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using EView = SClingScriptViews::EView;
	FString Screens;
	const bool bScreen = FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Screens);
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(), GetTransientPackage(),
		MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), TEXT("BP_ScriptAbility")), RF_Transient | RF_Transactional, nullptr, GWarn));
	if (!BP) return false;
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!Editors->OpenEditorForAsset(BP)) return false;
	ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(BP); };
	auto* Instance = Editors->FindEditorForAsset(BP, false);
	if (!Instance || Instance->GetEditorName() != TEXT("ClingActorScriptEditor")) return false;
	auto V = static_cast<FClingActorScriptEditor*>(Instance)->OpenInlineSource();
	if (!V) return false;
	auto Shot = [&](const TCHAR* File)
	{
		return !bScreen || TestTrue(File, ClingViewTest::Capture(V.ToSharedRef(), Screens, File));
	};
	auto Good = [&]
	{
		if (V->bError) AddError(V->Status.ToString());
		return !V->bError;
	};

	V->BeginAdd(SClingScriptViews::CppFunctions);
	V->NewName->SetText(INVTEXT("Adjust"));
	V->AddMember();
	if (!Good() || !TestTrue(TEXT("Native creation opens the declaration in the shared code editor"),
		V->View == EView::Text && !V->MethodForm && V->Code && BP->MethodDraft.Contains(TEXT("void Adjust()")))) return false;
	const FString Source = TEXT(
		"#include \"CoreMinimal.h\"\n\nUCLASS()\nclass AScript : public AActor\n{\n    GENERATED_BODY()\npublic:\n"
		"    // Keep the implementation in the asset.\n"
		"    int32 Adjust(TOptional<int32> Value) const\n    {\n        return Value.Get(0) * 2;\n    }\n\n"
		"    UFUNCTION(BlueprintCallable, Category=\"Combat|Score\", meta=(DisplayName=\"Score, \\\"Alpha\\\"\", "
		"ToolTip=\"https://example.org/score\", Tag, Custom=\"x,y=z\"))\n"
		"    int32 Score(int32 Base, FString& Label, UPARAM(ref) TArray<double>& Values, UPARAM(ref) int32& Total, int32 Extra = 3)\n"
		"    {\n        Label = TEXT(\"Score\");\n        Total += Adjust(Base) + Values.Num();\n        return Total + Extra;\n    }\n};\n");
	V->Code->SetText(FText::FromString(Source));
	V->SwitchTo(EView::Members);
	if (!Good() || !TestTrue(TEXT("Two method kinds in one document"), V->Doc.Members.Num() == 2 && V->Doc.Members[0].IsCppOnly())) return false;
	const FString WithHeaders = Source.Replace(TEXT("#include \"CoreMinimal.h\"\n"),
		TEXT("#include \"CoreMinimal.h\"\n#include \"Containers/Array.h\"\n"));
	if (!TestEqual(TEXT("Pasting the signature adds only the TArray header"), V->Doc.Text, WithHeaders)) return false;
	V->Selected = TEXT("Adjust");
	V->SelectInTree();
	V->ShowSelection();
	if (!Shot(TEXT("NativeBody.png"))) return false;
	V->Code->SetText(INVTEXT("        return Value.Get(0) * 3;"));
	V->EditSignature(false);
	const FString BodyEdit = WithHeaders.Replace(TEXT(" * 2;"), TEXT(" * 3;"));
	if (!TestTrue(TEXT("Native body patch touches only the chosen range"), V->View == EView::Text && !V->MethodForm &&
		V->Code->GetText().ToString().Equals(BodyEdit, ESearchCase::CaseSensitive))) return false;
	V->SwitchTo(EView::Members);
	V->Selected = TEXT("Score");
	V->SelectInTree();
	V->ShowSelection();
	V->EditSignature(false);
	if (!Good() || !TestTrue(TEXT("Uses Kismet details on a transient Blueprint"),
		V->MethodForm && V->MethodForm->Model->Inspector && V->MethodForm->Model->Entry() &&
		V->MethodForm->Model->Entry()->GetBlueprint() != BP && V->MethodForm->Model->Result())) return false;
	if (!Shot(TEXT("BlueprintSignature.png"))) return false;
	if (bScreen)
	{
		// Exercise the actual graph details callbacks, not a second mock UI.
		TSharedPtr<STableViewBase> DetailsTree;
		TFunction<TSharedPtr<SButton>(TSharedRef<SWidget>, FName)> FindButton;
		FindButton = [&](TSharedRef<SWidget> Widget, FName Name) -> TSharedPtr<SButton>
		{
			if (Widget->GetType() == TEXT("SDetailTree")) DetailsTree = StaticCastSharedRef<STableViewBase>(Widget);
			auto Tag = Widget->GetMetaData<FTagMetaData>();
			if (Tag && Tag->Tag == Name && Widget->GetType() == TEXT("SButton"))
				return StaticCastSharedRef<SButton>(Widget);
			auto* Children = Widget->GetChildren();
			for (int32 I = 0; I < Children->Num(); ++I)
				if (auto Button = FindButton(Children->GetChildAt(I), Name)) return Button;
			return {};
		};
		auto Graph = V->MethodForm->Model;
		const int32 Inputs = Graph->Entry()->UserDefinedPins.Num();
		const int32 Outputs = Graph->Result()->UserDefinedPins.Num();
		for (const TCHAR* Id : {TEXT("FunctionNewInputArg"), TEXT("FunctionNewOutputArg")})
		{
			auto Plus = FindButton(Graph->Inspector.ToSharedRef(), FName(Id));
			// The docked Inspector can show only a few rows. Kismet virtualizes
			// off-screen categories, including the Inputs and Outputs buttons.
			if (!Plus && DetailsTree && Graph->Inspector->GetPropertyView())
			{
				auto Window = FSlateApplication::Get().FindWidgetWindow(V.ToSharedRef());
				const int32 Rows = Graph->Inspector->GetPropertyView()->CountRows();
				for (int32 Row = 0; Window && Row < Rows && !Plus; Row += 2)
				{
					DetailsTree->SetScrollOffset(Row);
					FSlateApplication::Get().ForceRedrawWindow(Window.ToSharedRef());
					Plus = FindButton(Graph->Inspector.ToSharedRef(), FName(Id));
				}
			}
			if (!TestTrue(Id, Plus && Plus->IsEnabled())) return false;
			Plus->SimulateClick();
			if (auto Window = FSlateApplication::Get().FindWidgetWindow(V.ToSharedRef()))
				FSlateApplication::Get().ForceRedrawWindow(Window.ToSharedRef());
		}
		if (!TestTrue(TEXT("Both Kismet plus buttons updated only the scratch graph"),
			Graph->Entry()->UserDefinedPins.Num() == Inputs + 1 && Graph->Result()->UserDefinedPins.Num() == Outputs + 1 &&
			!BP->GeneratedClass->FindFunctionByName(TEXT("Score")) && BP->MethodDraft == BodyEdit)) return false;
		UE_LOG(LogTemp, Display, TEXT("ClingKindsUI Kismet input=+1 output=+1 actual buttons, draft untouched"));
		V->CancelSignature();
		V->EditSignature(false);
		if (!V->MethodForm) return false;
	}
	V->AddMember();
	if (!Good() || !TestTrue(TEXT("Unchanged form preserves literal spelling, comments and parameter interleaving"),
		BP->MethodDraft.Equals(BodyEdit, ESearchCase::CaseSensitive))) return false;
	V->EditSignature(false);
	if (!V->MethodForm) return false;
	V->MethodForm->Model->Entry()->MetaData.ToolTip = INVTEXT("Discard me");
	V->MethodForm->AddMetadata({TEXT("DiscardMe"), TEXT("value")});
	V->MethodForm->AddParameterMetadata(V->MethodForm->Model->Entry()->UserDefinedPins[1], {TEXT("DiscardMe"), TEXT("value")});
	V->MethodForm->Model->SetPrecision(V->MethodForm->Model->Entry()->UserDefinedPins[1], false, UEdGraphSchema_K2::PC_Float);
	V->CancelSignature();
	TestEqual(TEXT("Cancel discards pin and metadata edits together"), BP->MethodDraft, BodyEdit);
	V->EditSignature(false);
	auto Form = V->MethodForm;
	if (!Form) return false;
	auto* Start = Form->Model->Entry();
	if (!Start || Start->UserDefinedPins.Num() != 4) return false;
	Start->MetaData.ToolTip = INVTEXT("Scoring\nBonus");
	Start->MetaData.Keywords = INVTEXT("combat score");
	Start->UserDefinedPins.Last()->PinDefaultValue = TEXT("7");
	const auto ValuesPin = Start->UserDefinedPins[1];
	const auto TotalPin = Start->UserDefinedPins[2];
	const auto LabelPin = Form->Model->Result()->UserDefinedPins[0];
	Form->Page = 3;
	if (!TestTrue(TEXT("Change array element precision without changing a writable reference"),
		Form->Model->SetPrecision(ValuesPin, false, UEdGraphSchema_K2::PC_Float))) return false;
	Form->AddParameterMetadata(ValuesPin, {TEXT("DisplayName"), TEXT("Samples")});
	Form->AddParameterMetadata(TotalPin, {TEXT("DisplayName"), TEXT("Running score")});
	Form->AddParameterMetadata(LabelPin, {TEXT("ToolTip"), TEXT("Final label")});
	if (!Shot(TEXT("Parameters.png"))) return false;
	Form->Page = 1;
	Form->AddMetadata({TEXT("AdvancedDisplay"), TEXT("Extra")});
	if (!Shot(TEXT("Metadata.png"))) return false;
	Form->SelectPage(2);
	if (!Shot(TEXT("Declaration.png"))) return false;
	Form->AddMetadata({TEXT("tag"), TEXT("duplicate")});
	V->AddMember();
	if (!TestTrue(TEXT("Duplicate key cannot overwrite draft"), V->MethodForm == Form && V->bError && BP->MethodDraft == BodyEdit)) return false;
	Form->Custom.Pop();
	Form->RebuildMetadata();
	V->AddMember();
	if (!Good() || !TestTrue(TEXT("Native inspector and extended metadata combined"), BP->MethodDraft.Contains(TEXT("int32 Extra = 7")) &&
		BP->MethodDraft.Contains(TEXT("UPARAM(ref, meta=(DisplayName=\"Samples\")) TArray<float>& Values")) &&
		BP->MethodDraft.Contains(TEXT("UPARAM(ref, meta=(DisplayName=\"Running score\")) int32& Total")) &&
		BP->MethodDraft.Contains(TEXT("UPARAM(meta=(ToolTip=\"Final label\")) FString& Label")) &&
		BP->MethodDraft.Contains(TEXT("ToolTip=\"Scoring\\nBonus\"")) && BP->MethodDraft.Contains(TEXT("AdvancedDisplay=\"Extra\"")) &&
		BP->MethodDraft.Contains(TEXT("DisplayName=\"Score, \\\"Alpha\\\"\"")) && BP->MethodDraft.Contains(TEXT("Tag,")) && BP->MethodDraft.Contains(TEXT("Custom=\"x,y=z\"")) &&
		BP->MethodDraft.Contains(TEXT("return Value.Get(0) * 3;")) && BP->MethodDraft.Contains(TEXT("Total += Adjust(Base)")))) return false;
	V->SwitchTo(EView::Text);
	if (!Shot(TEXT("BothMethods.png"))) return false;
	const FString Final = BP->MethodDraft.Replace(TEXT("combat score"), TEXT("changed in source"))
		.Replace(TEXT("Running score"), TEXT("Points"));
	V->Code->SetText(FText::FromString(Final));
	V->SwitchTo(EView::Members);
	V->Selected = TEXT("Score");
	V->EditSignature(false);
	if (!V->MethodForm || !TestTrue(TEXT("Source metadata returned to Kismet"),
		V->MethodForm->Model->Entry()->MetaData.Keywords.ToString() == TEXT("changed in source") &&
		V->MethodForm->Model->MetadataFor(V->MethodForm->Model->Entry()->UserDefinedPins[2]).Num() == 1 &&
		V->MethodForm->Model->MetadataFor(V->MethodForm->Model->Entry()->UserDefinedPins[2])[0]->Value == TEXT("Points"))) return false;
	V->AddMember();
	if (!Good() || !TestEqual(TEXT("Second no-op round trip"), BP->MethodDraft, Final)) return false;
	V->Compile();
	if (!Good()) return false;
	auto* Function = BP->GeneratedClass->FindFunctionByName(TEXT("Score"));
	if (!TestNotNull(TEXT("Mixed draft compiled"), Function)) return false;
	TestEqual(TEXT("Source keyword reached the UFunction"), Function->GetMetaData(TEXT("Keywords")), FString(TEXT("changed in source")));
	TestNull(TEXT("The helper is absent from reflection"), BP->GeneratedClass->FindFunctionByName(TEXT("Adjust")));
	const FProperty* Extra = FindFProperty<FProperty>(Function, TEXT("Extra"));
	const auto* Total = FindFProperty<FIntProperty>(Function, TEXT("Total"));
	const auto* Values = FindFProperty<FArrayProperty>(Function, TEXT("Values"));
	const auto* Label = FindFProperty<FStrProperty>(Function, TEXT("Label"));
	if (!TestTrue(TEXT("Per-parameter metadata survives UI and source changes"),
		Total && Total->GetMetaData(TEXT("DisplayName")) == TEXT("Points") && Total->HasAnyPropertyFlags(CPF_ReferenceParm) &&
		Values && CastField<FFloatProperty>(Values->Inner) && Values->GetMetaData(TEXT("DisplayName")) == TEXT("Samples") &&
		Values->HasAllPropertyFlags(CPF_OutParm | CPF_ReferenceParm) && !Values->HasAnyPropertyFlags(CPF_ConstParm) &&
		Label && Label->GetMetaData(TEXT("ToolTip")) == TEXT("Final label"))) return false;
	FString Default;
	return TestTrue(TEXT("Default as resolved by an actual K2 call node"), Extra &&
		UEdGraphSchema_K2::FindFunctionParameterDefaultValue(Function, Extra, Default)) &&
		TestEqual(TEXT("Numeric default came back from the inspector"), Default, FString(TEXT("7")));
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptSignatureViewTest, "UECling.ScriptBlueprint.SignatureEditor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptSignatureViewTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest for Slate and Worker tests."));
		return true;
	}
	using EView = SClingScriptViews::EView;
	const FString Name = TEXT("BP_Ability_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8);
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		GetTransientPackage(), FName(*Name), RF_Transient | RF_Transactional, nullptr, GWarn));
	if (!TestNotNull(TEXT("Script Blueprint"), BP)) return false;
	TestFalse(TEXT("Factory starts with a clean empty class"), BP->bHasMethodDraft || BP->MethodDocument.Contains(TEXT("Evaluate")));
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!TestTrue(TEXT("Open Script Blueprint"), Editors->OpenEditorForAsset(BP))) return false;
	ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(BP); };
	auto* Instance = Editors->FindEditorForAsset(BP, false);
	if (!TestTrue(TEXT("Script toolkit"), Instance && Instance->GetEditorName() == TEXT("ClingActorScriptEditor"))) return false;
	auto Views = static_cast<FClingActorScriptEditor*>(Instance)->OpenInlineSource();
	if (!TestTrue(TEXT("Usable empty class"), Views && Views->Tree && !Views->Code && Views->Selected.IsEmpty())) return false;
	Views->BeginAdd(SClingScriptViews::Functions);
	if (!TestTrue(TEXT("New function form"), Views->MethodForm.IsValid())) return false;
	auto Form = Views->MethodForm;
	TestEqual(TEXT("No artificial input or result"), Form->Read().Declaration(), FString(TEXT("void ()")));
	Form->NameBox->SetText(INVTEXT("CalculateDamage"));
	Form->SetReturn(TEXT("double"));
	Form->AddParameter({TEXT("float"), TEXT("Multiplier"), EClingParameterMode::Value, TEXT("1.5f")});
	Form->AddParameter({TEXT("double"), TEXT("Base")});
	Views->AddMember();
	if (!TestTrue(TEXT("Bad default order leaves form open"), Views->bError && Views->MethodForm == Form &&
		!BP->MethodDraft.Contains(TEXT("CalculateDamage")))) return false;
	Form->MoveParameter(1, -1);
	Form->AddParameter({TEXT("bool"), TEXT("Discarded")});
	Form->RemoveParameter(2);
	const FString Body = TEXT("\t\t// Damage uses the active multiplier.\n\t\treturn Base * Multiplier;");
	Form->SelectPage(2);
	if (!TestTrue(TEXT("New body page offers only the generated stub"), Form->BodyEditor &&
		Form->BodyEditor->GetText().ToString() == TEXT("\t\treturn {};"))) return false;
	Form->BodyEditor->SetText(FText::FromString(Body));
	Form->SelectPage(0);
	Form->SelectPage(2);
	if (!TestTrue(TEXT("Switching tabs preserves a private body buffer"), !BP->bHasMethodDraft &&
		Form->BodyEditor->GetText().ToString() == Body)) return false;
	Views->AddMember();
	if (!TestTrue(TEXT("Applied function to draft"), !Views->MethodForm && Views->Code && Views->Selected == TEXT("CalculateDamage"))) return false;
	TestEqual(TEXT("Only the body reaches the member editor"), Views->Code->GetText().ToString(), Body);
	Views->SwitchTo(EView::Text);
	const FString Original = BP->MethodDraft;
	TestTrue(TEXT("Source matches preview"), Original.Contains(TEXT("double CalculateDamage(double Base, float Multiplier = 1.5f)")));
	Views->SwitchTo(EView::Members);
	Views->EditSignature(false);
	if (!TestTrue(TEXT("Edit existing function"), Views->MethodForm.IsValid())) return false;
	Views->MethodForm->AddParameter({TEXT("int32"), TEXT("Bonus"), EClingParameterMode::Value, TEXT("0")});
	FString Screens;
	const bool bScreen = FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Screens);
	if (bScreen) TestTrue(TEXT("Signature editor screenshot"), ClingViewTest::Capture(Views.ToSharedRef(), Screens, TEXT("EditSignature.png")));
	Views->MethodForm->SelectPage(2);
	const FString Preview = Views->MethodForm->Preview(false).ToString();
	TestTrue(TEXT("Body header shows unapplied parameters and defaults"),
		Preview.Contains(TEXT("double CalculateDamage(double Base, float Multiplier = 1.5f, int32 Bonus = 0)")));
	FString Before, After;
	Views->BuildContext(Before, After);
	TestTrue(TEXT("Completion sees the proposed signature once"), Before.Contains(Preview) &&
		!Before.Contains(Body) && After.TrimStart().StartsWith(TEXT("}")));
	Views->MethodForm->BodyEditor->SetText(INVTEXT("return 99;"));
	Views->CancelSignature();
	TestEqual(TEXT("Cancel made no edits"), BP->MethodDraft, Original);
	Views->EditSignature(false);
	Views->MethodForm->AddParameter({TEXT("int32"), TEXT("Bonus"), EClingParameterMode::Value, TEXT("0")});
	Views->MethodForm->SelectPage(2);
	if (!TestEqual(TEXT("Reopen keeps the original body"), Views->MethodForm->BodyEditor->GetText().ToString(), Body)) return false;
	if (!TestTrue(TEXT("The body page identifies the actual editor"), Views->ActiveEditor() == Views->MethodForm->BodyEditor &&
		!Views->ActiveEditor()->GetProviderDetail().IsEmpty())) return false;
	Views->MethodForm->BodyEditor->SetText(INVTEXT("return 0; } void Other() {"));
	Views->AddMember();
	if (!TestTrue(TEXT("Body cannot escape its function"), Views->bError && Views->MethodForm && BP->MethodDraft == Original)) return false;
	const FString EditedBody = Body.Replace(TEXT("Multiplier;"), TEXT("Multiplier + Bonus;"));
	Views->MethodForm->BodyEditor->SetText(FText::FromString(EditedBody));
	TestFalse(TEXT("Editing clears the previous body validation error"), Views->bError);
	if (bScreen) TestTrue(TEXT("Body page screenshot"), ClingViewTest::Capture(Views.ToSharedRef(), Screens, TEXT("EditBody.png")));
	Views->AddMember();
	if (!TestTrue(TEXT("Body and pins applied together"), !Views->MethodForm && Views->Code &&
		Views->Code->GetText().ToString() == EditedBody && BP->MethodDraft.Contains(Preview))) return false;
	Views->Compile();
	if (Views->bError)
	{
		AddError(Views->Status.ToString());
		return false;
	}
	TestTrue(TEXT("Typed graph published"), BP->HasCompiledMethod() && BP->GeneratedClass->FindFunctionByName(TEXT("CalculateDamage")) &&
		!BP->GeneratedClass->FindFunctionByName(TEXT("Evaluate")));
	if (bScreen) TestTrue(TEXT("Method editor screenshot"), ClingViewTest::Capture(Views.ToSharedRef(), Screens, TEXT("TypedBody.png")));
	Views->SwitchTo(EView::Text);
	if (bScreen) TestTrue(TEXT("Full document screenshot"), ClingViewTest::Capture(Views.ToSharedRef(), Screens, TEXT("TypedSource.png")));
	Views->SwitchTo(EView::Members);
	Views->EditSignature(false);
	if (!TestTrue(TEXT("Published name locked"), Views->MethodForm.IsValid() && Views->MethodForm->NameBox->IsReadOnly()))
		return false;
	Views->CancelSignature();
	Views->BeginAdd(SClingScriptViews::Variables);
	Views->NewName->SetText(INVTEXT("History"));
	Views->FieldType->Type = TEXT("TArray<FVector>");
	Views->AddMember();
	if (!TestTrue(TEXT("Type outside the preset menu"), Views->Selected == TEXT("History") &&
		Views->Doc.Find(TEXT("History")) && Views->Doc.Find(TEXT("History"))->Type == TEXT("TArray<FVector>"))) return false;
	Views->Compile();
	if (Views->bError) { AddError(Views->Status.ToString()); return false; }
	return TestNotNull(TEXT("Published container property"), FindFProperty<FArrayProperty>(BP->GeneratedClass, TEXT("History")));
}
#endif
