// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0
#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptVariableDetails.h"
#include "Asset/ClingViewTestUtils.h"
#include "Asset/SClingScriptViews.h"
#include "Editor.h"
#include "GameFramework/Actor.h"
#include "Input/HittestGrid.h"
#include "ISinglePropertyView.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/ScopeExit.h"
#include "PropertyHandle.h"
#include "SGraphActionMenu.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SScrollBox.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingMethodTabsTest, "UECling.ScriptBlueprint.MethodTabs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingMethodTabsTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using EView = SClingScriptViews::EView;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = AActor::StaticClass();
	auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(),
			TEXT("BP_DamageRules")), RF_Transactional | RF_Transient, nullptr, GWarn));
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!BP || !Editors->OpenEditorForAsset(BP)) return false;
	ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(BP); };
	auto* Instance = Editors->FindEditorForAsset(BP, false);
	if (!Instance || Instance->GetEditorName() != TEXT("ClingActorScriptEditor")) return false;
	const auto V = static_cast<FClingActorScriptEditor*>(Instance)->OpenInlineSource();
	if (!V) return false;
	const auto Check = [&](const TCHAR* What, bool bSuccess)
	{
		if (TestTrue(What, bSuccess)) return true;
		AddError(FString::Printf(TEXT("Selected %s, tabs %d, %s"), *V->Selected, V->MethodTabs.Num(), *V->Status.ToString()));
		return false;
	};
	auto Select = [&](const TCHAR* Name)
	{
		return V->Tree && V->Tree->SelectItemByName(FName(Name), ESelectInfo::OnMouseClick) && V->Selected == Name;
	};
	auto Ctrl = [&](FKey Key)
	{
		const FModifierKeysState Modifiers(false, false, true, false, false, false, false, false, false);
		return V->OnPreviewKeyDown(FGeometry(), FKeyEvent(Key, Modifiers, 0, false, 0, 0)).IsEventHandled();
	};
	const FString Evaluate = TEXT("        const int32 Base = ScaleDamage(Value);\n        return LimitDamage(Base + Bonus);");
	const FString Input = TEXT("#include \"CoreMinimal.h\"\n\nUCLASS()\nclass AScript : public AActor\n{\n    GENERATED_BODY()\npublic:\n")
		TEXT("    UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 Bonus;\n\n")
		TEXT("    UFUNCTION(BlueprintCallable)\n    int32 Evaluate(int32 Value)\n    {\n") + Evaluate + TEXT("\n    }\n\n")
		TEXT("    virtual int32 ScaleDamage(int32 Raw) const\n    {\n        return Raw * 2;\n    }\n\n")
		TEXT("    int32 LimitDamage(int32 Damage) const\n    {\n        return FMath::Clamp(Damage, 0, 80);\n    }\n\n")
		TEXT("    void OnConstruction(const FTransform& Transform) override\n    {\n        Super::OnConstruction(Transform);\n    }\n};\n");
	V->SwitchTo(EView::Text);
	V->Code->SetText(FText::FromString(Input));
	const FString Seed = BP->MethodDraft;
	if (!Check(TEXT("Only automatic includes may change the initial source"),
		Seed.EndsWith(Input.Mid(Input.Find(TEXT("UCLASS()"))), ESearchCase::CaseSensitive))) return false;
	if (Seed != Input) AddInfo(TEXT("Headers in draft: ") + Seed.Left(Seed.Find(TEXT("UCLASS()"))));
	int32 BodyRow = 0;
	for (TCHAR C : Seed.Left(Seed.Find(TEXT("const int32 Base")))) BodyRow += C == '\n';
	V->JumpTo(BodyRow, 0);
	V->SwitchTo(EView::Members);
	if (!Check(TEXT("Projection opens just the selected function"), V->View == EView::Members &&
		V->MethodTabs.Num() == 1 && V->Selected == TEXT("Evaluate") && V->Code)) return false;
	auto First = V->Code;
	FString ExpectedEditor;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingExpectedCodeView="), ExpectedEditor) &&
		!Check(TEXT("Expected body editor"), First->GetHosted().IsValid() == (ExpectedEditor == TEXT("hosted")))) return false;
	V->JumpTo(1, 15);
	const auto FirstCursor = First->GetCursorLocation();
	if (!Check(TEXT("Open virtual function"), Select(TEXT("ScaleDamage")) && V->Code && V->Code != First)) return false;
	auto Scale = V->Code;
	Scale->SetText(INVTEXT("        return Raw * 3;"));
	V->JumpTo(0, 17);
	if (!Check(TEXT("Open a third function"), Select(TEXT("LimitDamage")) && V->Code && V->MethodTabs.Num() == 3)) return false;
	V->Code->SetText(INVTEXT("        return FMath::Clamp(Damage, 0, 100);"));
	if (!Check(TEXT("Switch back by shortcut, preserving the editor and cursor"), Ctrl(EKeys::PageUp) && V->Code == Scale &&
		Scale->GetCursorLocation() == FTextLocation(0, 17) && Ctrl(EKeys::PageUp) && V->Code == First &&
		First->GetCursorLocation() == FirstCursor && V->MethodTabs.Num() == 3)) return false;
	const auto Edited = Seed.Replace(TEXT("Raw * 2"), TEXT("Raw * 3")).Replace(TEXT("0, 80"), TEXT("0, 100"));
	if (!TestEqual(TEXT("Both edits in the same draft"), BP->MethodDraft, Edited)) return false;
	FString Before, After;
	V->BuildContext(Before, After);
	if (!Check(TEXT("Completion sees updates in other tabs"), After.Contains(TEXT("Raw * 3")) && After.Contains(TEXT("0, 100")))) return false;
	FString Screens;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingTabCapture="), Screens))
	{
		const auto Window = FSlateApplication::Get().FindWidgetWindow(V.ToSharedRef());
		if (!Check(TEXT("Method tabs in the asset editor"), Window &&
			ClingViewTest::Capture(Window->GetContent(), Screens, TEXT("tabs.png")))) return false;
	}
	V->SwitchTo(EView::Base);
	V->SwitchTo(EView::Members);
	if (!Check(TEXT("Base page and property editor retain tabs"), V->Code == First && Select(TEXT("Bonus")) &&
		!V->Code && V->MethodTabs.Num() == 3 && Select(TEXT("Evaluate")) && V->Code == First)) return false;
	const FString OpenBlock = TEXT("        if (Value > 0)\n        {\n            return 1;");
	First->SetText(FText::FromString(OpenBlock));
	if (!Check(TEXT("Toggle initializer with an unfinished function elsewhere"), Select(TEXT("Bonus")) &&
		V->VariableDetails.IsValid() && V->VariableDetails.Pin()->SetInitializer(true) &&
		V->VariableDetails.Pin()->SetInitializer(false) && BP->MethodDraft.Contains(TEXT("int32 Bonus;")) &&
		V->VariableDetails.Pin()->SetInitializer(true))) return false;
	V->ShowSelection();
	if (!Check(TEXT("Edit default with an unmatched brace in a function"), V->PropertyView &&
		V->PropertyView->GetPropertyHandle()->SetValue(int32(15)) == FPropertyAccess::Success && V->DefaultLiteral == TEXT("15"))) return false;
	if (!Check(TEXT("Switch back and edit the same default again"), Select(TEXT("Evaluate")) && V->Code == First &&
		Select(TEXT("Bonus")) && V->PropertyView && V->DefaultLiteral == TEXT("15") &&
		V->PropertyView->GetPropertyHandle()->SetValue(int32(5)) == FPropertyAccess::Success && V->DefaultLiteral == TEXT("5") &&
		Select(TEXT("ScaleDamage")) && V->Code == Scale)) return false;
	Scale->SetText(INVTEXT("        return Raw * 4;"));
	V->ActivateTab(TEXT("LimitDamage"));
	V->Code->SetText(INVTEXT("        return FMath::Clamp(Damage, 0, 120);"));
	V->ActivateTab(TEXT("Evaluate"));
	if (!Check(TEXT("Incomplete drafts can be visited but never compiled"), V->Code == First &&
		First->GetText().ToString() == OpenBlock && !V->CompileDocument() && BP->bHasMethodDraft)) return false;
	First->SetText(FText::FromString(Evaluate));
	const auto Repaired = Edited.Replace(TEXT("Raw * 3"), TEXT("Raw * 4")).Replace(TEXT("0, 100"), TEXT("0, 120"))
		.Replace(TEXT("int32 Bonus;"), TEXT("int32 Bonus = 5;"));
	if (!Check(TEXT("Repair preserves both other bodies and surrounding text"),
		BP->MethodDraft.Equals(Repaired, ESearchCase::CaseSensitive) && V->CompileDocument() && !BP->bHasMethodDraft)) return false;
	int32 Result = 0;
	if (!Check(TEXT("Compiled bodies run together"), BP->GeneratedClass &&
		BP->InvokeMethod(BP->GeneratedClass->GetDefaultObject(), 3, Result) && Result == 17)) return false;
	AddInfo(FString::Printf(TEXT("SBP method tabs: %s, three editors, repaired draft result=%d"), *ExpectedEditor, Result));

	// Changing a body via full-source editing invalidates its old undo stack.
	V->SwitchTo(EView::Text);
	const FString Updated = Repaired.Replace(TEXT("Raw * 4"), TEXT("Raw * 6"));
	V->Code->SetText(FText::FromString(Updated));
	V->JumpTo(BodyRow, 10);
	V->SwitchTo(EView::Members);
	Scale->SetText(INVTEXT("        return 999;"));
	if (!Check(TEXT("Hidden editor cannot edit the active function"), BP->MethodDraft == Updated &&
		Select(TEXT("ScaleDamage")) && V->Code != Scale && V->Code->GetText().ToString().Contains(TEXT("Raw * 6")))) return false;
	Scale->SetText(INVTEXT("        return 998;"));
	if (!Check(TEXT("Replaced editor cannot undo a source edit"), BP->MethodDraft == Updated)) return false;
	V->CloseTab(TEXT("Evaluate"));
	if (!Check(TEXT("Close inactive, then active and last tabs without deleting code"),
		V->Selected == TEXT("ScaleDamage") && Ctrl(EKeys::F4) && V->Selected == TEXT("LimitDamage") &&
		Ctrl(EKeys::F4) && !V->Code && V->MethodTabs.IsEmpty() && BP->MethodDraft == Updated)) return false;
	if (!Check(TEXT("Reopen, no duplicate, wrap and close others"),
		Select(TEXT("Evaluate")) && Select(TEXT("OnConstruction")) && Select(TEXT("Evaluate")) &&
		V->MethodTabs.Num() == 2 && Ctrl(EKeys::PageUp) && V->Selected == TEXT("OnConstruction"))) return false;
	V->CloseOtherTabs(false);
	if (!Check(TEXT("Keep only the active tab"), V->MethodTabs.Num() == 1 && V->TabIndex(TEXT("OnConstruction")) == 0)) return false;
	V->CloseOtherTabs(true);
	if (!Check(TEXT("Close all retains the draft"), V->MethodTabs.IsEmpty() && BP->MethodDraft == Updated &&
		Select(TEXT("Evaluate")) && Select(TEXT("OnConstruction")))) return false;
	V->DeleteMember(false);
	if (!Check(TEXT("Delete removes the declaration and only its own tab"), V->MethodTabs.Num() == 1 &&
		V->Selected == TEXT("Evaluate") && !BP->MethodDraft.Contains(TEXT("OnConstruction")))) return false;
	V->EditSignature(false);
	if (!Check(TEXT("Signature form blocks accidental tab close"), V->MethodForm && Ctrl(EKeys::F4) &&
		V->MethodForm && V->MethodTabs.Num() == 1 && V->Selected == TEXT("Evaluate"))) return false;
	V->CancelSignature();
	V->Revert();
	if (!Check(TEXT("Discard reloads published code, no stale tabs"), !BP->bHasMethodDraft && Select(TEXT("ScaleDamage")) &&
		V->Code && V->Code->GetText().ToString().Contains(TEXT("Raw * 4")) && V->MethodTabs.Num() == 2)) return false;
	if (!Check(TEXT("Forward shortcut wraps"), Ctrl(EKeys::PageDown) && V->Selected == TEXT("Evaluate"))) return false;
	V->EditSignature(false);
	if (!V->MethodForm || !V->NewName) return false;
	V->NewName->SetText(INVTEXT("CalculateDamage"));
	V->AddMember();
	if (!Check(TEXT("Renaming retains tab order"), !V->MethodForm && V->TabIndex(TEXT("CalculateDamage")) == 0 &&
		V->TabIndex(TEXT("Evaluate")) == INDEX_NONE && V->TabIndex(TEXT("ScaleDamage")) == 1 && V->MethodTabs.Num() == 2)) return false;

	if (!Screens.IsEmpty())
	{
		// Exercise the actual tab buttons via this test window's hit-test grid.
		auto& Slate = FSlateApplication::Get();
		const auto Window = Slate.FindWidgetWindow(V.ToSharedRef());
		if (!Window) return false;
		const auto Click = [&](int32 Index, FKey Key, bool bClose = false)
		{
			Slate.ForceRedrawWindow(Window.ToSharedRef());
			if (Index >= V->TabStrip->NumSlots()) return false;
			const auto& Rect = V->TabStrip->GetSlot(Index).GetWidget()->GetCachedGeometry();
			const auto Size = Rect.GetLocalSize();
			if (Size.X <= 24 || Size.Y <= 0) return false;
			const FVector2D Center = Rect.LocalToAbsolute(FVector2D(bClose ? Size.X - 12 : Size.X * .5, Size.Y * .5));
			auto Hit = Window->GetHittestGrid().GetBubblePath(Center, 0.f, false, 0);
			if (Hit.IsEmpty() || Hit[0].Widget != Window || !Hit.ContainsByPredicate([](const FWidgetAndPointer& W)
				{ return W.Widget->GetType() == TEXT("SButton"); })) return false;
			const FWidgetPath Path(Hit);
			const TSet<FKey> None, Held{Key};
			Slate.RoutePointerMoveEvent(Path, FPointerEvent(0, Center, Center, None, EKeys::Invalid, 0, FModifierKeysState()), true);
			Slate.RoutePointerDownEvent(Path, FPointerEvent(0, Center, Center, Held, Key, 0, FModifierKeysState()));
			Slate.RoutePointerUpEvent(Path, FPointerEvent(0, Center, Center, None, Key, 0, FModifierKeysState()));
			return true;
		};
		const auto Saved = BP->MethodDraft;
		if (!Check(TEXT("Click focuses the body"), Click(1, EKeys::LeftMouseButton) && V->Selected == TEXT("ScaleDamage") &&
			V->Code && V->Code->GetTextWidget()->HasKeyboardFocus())) return false;
		if (!Check(TEXT("Click X closes the inactive tab only"), Click(0, EKeys::LeftMouseButton, true) &&
			V->MethodTabs.Num() == 1 && V->Selected == TEXT("ScaleDamage"))) return false;
		if (!Check(TEXT("Middle click closes without deleting"), Click(0, EKeys::MiddleMouseButton) && V->MethodTabs.IsEmpty() &&
			!V->Code && BP->MethodDraft.Equals(Saved, ESearchCase::CaseSensitive))) return false;
		AddInfo(TEXT("Tab strip: routed pointer, focus, close button, middle click passed"));
	}
	return true;
}

#endif
