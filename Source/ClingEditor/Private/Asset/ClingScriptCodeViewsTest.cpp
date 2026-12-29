#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/SClingScriptViews.h"
#include "ClingScriptBlueprint.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "InputCoreTypes.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Misc/AutomationTest.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "UObject/StrongObjectPtr.h"
#include "Widgets/Layout/SExpandableArea.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptCodeViewsTest, "UECling.ScriptBlueprint.CodeViews",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptCodeViewsTest::RunTest(const FString&)
{
	using ELevel = SClingScriptViews::ELevel;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	const FName Name = MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), TEXT("BP_Preview"));
	TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), GetTransientPackage(), Name, RF_Transient | RF_Transactional, nullptr, GWarn)));
	if (!TestNotNull(TEXT("Asset"), BP.Get())) return false;
	const FString Sample = FClingScriptDocument::EmptyClass(*BP).Replace(TEXT("};"), TEXT(
		"    UFUNCTION(BlueprintCallable)\n    int32 Score(int32 Value) { return Value + 1; }\n"
		"    UFUNCTION(BlueprintPure)\n    int32 Other(int32 Value) const { return Value + 1; }\n"
		"    int32 Helper() { return 3; }\n};"));
	FClingScriptDocument::SetDraft(*BP, Sample);
	const auto Revision = BP->MethodRevision;
	TSharedRef<SClingScriptViews> Panel = SNew(SClingScriptViews, BP.Get());
	const FString Component = TEXT("TObjectPtr<USceneComponent> DefaultSceneRoot;");
	const FString Reflected = TEXT("UPROPERTY() ") + Component;
	TFunction<TSharedPtr<SWidget>(TSharedRef<SWidget>, FName)> FindWidget;
	FindWidget = [&](TSharedRef<SWidget> Widget, FName Type) -> TSharedPtr<SWidget>
	{
		if (Widget->GetType() == Type) return Widget;
		FChildren* Children = Widget->GetChildren();
		for (int32 I = 0; I < Children->Num(); ++I)
			if (auto Result = FindWidget(Children->GetChildAt(I), Type)) return Result;
		return {};
	};
	const auto Area = StaticCastSharedPtr<SExpandableArea>(FindWidget(Panel, TEXT("SExpandableArea")));
	if (!TestNotNull(TEXT("Component section"), Area.Get())) return false;
	// This panel is unattached in headless mode. Run the same bound-attribute
	// update that a visible Slate hierarchy performs before painting.
	Area->UpdateAllAttributes();
	if (!TestTrue(TEXT("Component section starts open"), Area->IsExpanded() && Area->GetVisibility().IsVisible())) return false;
	const auto MemberText = StaticCastSharedPtr<SMultiLineEditableText>(FindWidget(Area.ToSharedRef(), TEXT("SMultiLineEditableText")));
	if (!TestNotNull(TEXT("Selectable declaration text"), MemberText.Get())) return false;
	MemberText->UpdateAllAttributes();
	TestTrue(TEXT("Generated declarations are read only"), MemberText->IsTextReadOnly());
	TestEqual(TEXT("Declaration text in the control"), MemberText->GetText().ToString(), Reflected);
	Area->SetExpanded(false);
	TestFalse(TEXT("Declaration section can collapse"), Area->IsExpanded());
	Area->SetExpanded(true);
	TestTrue(TEXT("Members shows the generated property without adding a user field"),
		Panel->ComponentDeclarations.ToString() == Reflected && !Panel->Doc.Find(TEXT("DefaultSceneRoot")));
	Panel->SwitchTo(SClingScriptViews::EView::Text);
	const auto Original = Panel->Code;
	FString Before, After;
	Panel->BuildContext(Before, After);
	TestTrue(TEXT("The language provider gets the tree without changing the document"),
		Before.Contains(Component) && Before.Contains(TEXT("Components/SceneComponent.h")) && !Sample.Contains(Component));
	Panel->SetLevel(ELevel::Expanded);
	if (!TestTrue(TEXT("Expanded"), Panel->Level == ELevel::Expanded)) return false;
	Area->UpdateAllAttributes();
	Panel->BuildExpandedContext(Before, After);
	TestTrue(TEXT("Expanded reflects the component inside the class exactly once, including its language context"),
		!Area->GetVisibility().IsVisible() && Panel->PreviewText.Contains(Reflected + TEXT("\n};")) && !Before.Contains(Component) &&
		Before.Contains(TEXT("Components/SceneComponent.h")) &&
		Panel->PreviewText.Find(Component) == Panel->PreviewText.Find(Component, ESearchCase::CaseSensitive, ESearchDir::FromEnd));
	TestTrue(TEXT("Implementation pair, untouched helper"), Panel->PreviewText.Contains(TEXT("Score(int32 Value);")) &&
		Panel->PreviewText.Contains(TEXT("virtual int32 Score_Implementation(int32 Value)")) &&
		Panel->PreviewText.Contains(TEXT("Other_Implementation(int32 Value) const")) &&
		!Panel->PreviewText.Contains(TEXT("Helper_Implementation")));
	Panel->SetLevel(ELevel::Worker);
	if (!TestTrue(TEXT("Shared generator"), Panel->Level == ELevel::Worker &&
		Panel->PreviewText.Contains(TEXT("UEClingMethod_Score")) && Panel->PreviewText.Contains(TEXT(" : public AActor")) &&
		Panel->PreviewText.Contains(Component) && Panel->PreviewText.Contains(TEXT("UEClingConstruct_V1")) &&
		!Panel->PreviewText.Contains(TEXT("FClingMethodView")))) return false;
	const auto& Text = Panel->PreviewText;
	const int32* Begin = Panel->BodyOffsets.Find(TEXT("Score"));
	if (!TestNotNull(TEXT("Writable body map"), Begin)) return false;
	TestTrue(TEXT("Same text in different views"), *Begin < Panel->BodyOffsets.FindRef(TEXT("Other")) &&
		Text.Mid(*Begin).StartsWith(TEXT(" return Value + 1;")));
	int32 Row = 0;
	for (int32 I = 0; I < *Begin; ++I) if (Text[I] == '\n') ++Row;
	Panel->JumpTo(Row, 3);
	const FKeyEvent Jump(EKeys::F12, FModifierKeysState(), 0, false, 0, 0);
	if (!TestTrue(TEXT("F12 in Worker C++ is handled by the view"),
		Panel->OnPreviewKeyDown(Panel->GetCachedGeometry(), Jump).IsEventHandled())) return false;
	TestTrue(TEXT("Return to original widget"), Panel->Code == Original && Panel->Level == ELevel::Source);
	const auto* Score = Panel->Doc.Find(TEXT("Score"));
	TestTrue(TEXT("Map the actual inline column"), Score && Panel->Code->GetCursorLocation() ==
		FTextLocation(Score->Line - 1, Score->Begin - Sample.Left(Score->Begin).Find(TEXT("\n"), ESearchCase::CaseSensitive,
			ESearchDir::FromEnd) - 1 + 3));
	TestTrue(TEXT("No draft or publication changes"), BP->MethodDraft == Sample && BP->MethodRevision == Revision);
	auto* Tree = BP->SimpleConstructionScript.Get();
	if (!TestNotNull(TEXT("Actor component tree"), Tree)) return false;
	auto ChangeTree = [&]()
	{
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP.Get());
		TestTrue(TEXT("Kismet dirties the open panel"), Panel->bComponentsDirty);
		Panel->Tick(Panel->GetCachedGeometry(), 0.0, 0.f);
		Area->UpdateAllAttributes();
		MemberText->UpdateAllAttributes();
	};
	auto* Mesh = Tree->CreateNode(UStaticMeshComponent::StaticClass(), TEXT("WeaponMesh"));
	Tree->AddNode(Mesh);
	ChangeTree();
	const FString Weapon = TEXT("UPROPERTY() TObjectPtr<UStaticMeshComponent> WeaponMesh;");
	TestTrue(TEXT("Source shows the new member separately"), Area->GetVisibility().IsVisible() &&
		MemberText->GetText().ToString().Contains(Weapon) &&
		Panel->Code == Original && Panel->Code->GetText().ToString() == Sample);
	Panel->SetLevel(ELevel::Expanded);
	Mesh->SetVariableName(TEXT("RenamedMesh"));
	ChangeTree();
	TestTrue(TEXT("An open Expanded view follows a rename"),
		Panel->Code->GetText().ToString().Contains(TEXT("UPROPERTY() TObjectPtr<UStaticMeshComponent> RenamedMesh;")) &&
		!Panel->PreviewText.Contains(TEXT("WeaponMesh")));
	Panel->SetLevel(ELevel::Worker);
	TestTrue(TEXT("Worker contains the actual member"), Panel->Level == ELevel::Worker &&
		Panel->PreviewText.Contains(TEXT("TObjectPtr<UStaticMeshComponent> RenamedMesh;")));
	Tree->RemoveNode(Mesh);
	ChangeTree();
	TestTrue(TEXT("Open Worker drops the removed member"),
		Panel->Code->GetText().ToString().Contains(Component) && !Panel->PreviewText.Contains(TEXT("RenamedMesh")));
	Panel->SetLevel(ELevel::Source);
	Panel->BuildContext(Before, After);
	TestTrue(TEXT("Source, draft, revision and authored variable list survive tree edits"), Panel->Code == Original &&
		!Before.Contains(TEXT("RenamedMesh")) && Before.Contains(Component) && BP->NewVariables.IsEmpty() &&
		BP->MethodDraft == Sample && BP->MethodRevision == Revision && Panel->Code->GetText().ToString() == Sample);
	Panel->Code->SetText(FText::FromString(Sample + TEXT("{")));
	Panel->SetLevel(ELevel::Worker);
	TestTrue(TEXT("Broken draft stays editable"), Panel->Level == ELevel::Source && BP->MethodDraft.EndsWith(TEXT("{")));
	return true;
}
#endif
