#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/SClingScriptViews.h"
#include "ClingScriptBlueprint.h"
#include "InputCoreTypes.h"
#include "Misc/AutomationTest.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "UObject/StrongObjectPtr.h"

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
	Panel->SwitchTo(SClingScriptViews::EView::Text);
	const auto Original = Panel->Code;
	FString Before, After;
	Panel->BuildContext(Before, After);
	const FString Component = TEXT("TObjectPtr<USceneComponent> DefaultSceneRoot;");
	TestTrue(TEXT("The language provider gets the tree without changing the document"),
		Before.Contains(Component) && Before.Contains(TEXT("Components/SceneComponent.h")) && !Sample.Contains(Component));
	Panel->SetLevel(ELevel::Expanded);
	if (!TestTrue(TEXT("Expanded"), Panel->Level == ELevel::Expanded)) return false;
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
	Panel->Code->SetText(FText::FromString(Sample + TEXT("{")));
	Panel->SetLevel(ELevel::Worker);
	TestTrue(TEXT("Broken draft stays editable"), Panel->Level == ELevel::Source && BP->MethodDraft.EndsWith(TEXT("{")));
	return true;
}
#endif
