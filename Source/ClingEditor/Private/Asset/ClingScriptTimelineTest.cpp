// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0
#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingScriptBlueprintEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingViewTestUtils.h"
#include "Asset/SClingScriptViews.h"
#include "ClingCompileTimeline.h"
#include "Editor.h"
#include "Framework/Docking/TabManager.h"
#include "GameFramework/Actor.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Text/STextBlock.h"

namespace ClingScriptTimelineTest
{
static TSharedPtr<SWidget> Find(const TSharedRef<SWidget>& Root, FName Type, FName Tag = NAME_None)
{
	if (Root->GetType() == Type && (Tag.IsNone() || Root->GetTag() == Tag)) return Root;
	FChildren* Children = Root->GetChildren();
	for (int32 I = 0; Children && I < Children->Num(); ++I)
		if (auto Found = Find(Children->GetChildAt(I), Type, Tag)) return Found;
	return nullptr;
}

static void CollectText(const TSharedRef<SWidget>& Root, FString& Text)
{
	if (Root->GetType() == TEXT("STextBlock"))
		Text += StaticCastSharedRef<STextBlock>(Root)->GetText().ToString() + TEXT("\n");
	FChildren* Children = Root->GetChildren();
	for (int32 I = 0; Children && I < Children->Num(); ++I)
		CollectText(Children->GetChildAt(I), Text);
}

struct FWindow
{
	TStrongObjectPtr<UClingScriptBlueprint> Asset;
	TSharedPtr<SClingScriptViews> View;
	TSharedPtr<FTabManager> Tabs;
	TSharedPtr<SWidget> Chart;
	TSharedPtr<SButton> Button;
	TSharedPtr<SCheckBox> Filter;

	~FWindow()
	{
		if (GEditor && Asset.IsValid()) GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Asset.Get());
	}

	bool Open(const FString& Folder, bool bActor)
	{
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = bActor ? AActor::StaticClass() : UObject::StaticClass();
		const FString Path = Folder / TEXT("BP_DamageRules");
		Asset.Reset(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			CreatePackage(*Path), TEXT("BP_DamageRules"), RF_Transactional | RF_Transient, nullptr, GWarn)));
		if (!Asset.IsValid()) return false;
		FClingScriptDocument::SetDraft(*Asset, FClingScriptDocument::EmptyClass(*Asset).Replace(TEXT("};"),
			*FString::Printf(TEXT("    UFUNCTION(BlueprintCallable)\n    int32 Score(int32 Value) { return Value + %d; }\n};"), bActor ? 30 : 50)));
		auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
		if (!Editors->OpenEditorForAsset(Asset.Get())) return false;
		auto* Editor = Editors->FindEditorForAsset(Asset.Get(), false);
		if (!Editor) return false;
		if (bActor && Editor->GetEditorName() == TEXT("ClingActorScriptEditor"))
			Tabs = static_cast<FClingActorScriptEditor*>(Editor)->GetTabManager();
		else if (!bActor && Editor->GetEditorName() == TEXT("ClingScriptBlueprintEditor"))
			Tabs = static_cast<FClingScriptBlueprintEditor*>(Editor)->GetTabManager();
		if (!Tabs || !Tabs->HasTabSpawner(ClingCompileTimeline::AssetTabId)) return false;
		auto Source = Tabs->TryInvokeTab(ClingScriptBlueprintSourceTabId);
		if (!Source) return false;
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingCheckTimelineLayout")))
		{
			auto Timeline = Tabs->FindExistingLiveTab(ClingCompileTimeline::AssetTabId);
			if (!Timeline || !Timeline->GetParentDockTabStack() ||
				Timeline->GetParentDockTabStack() != Source->GetParentDockTabStack()) return false;
		}
		View = StaticCastSharedPtr<SClingScriptViews>(Find(Source->GetContent(), TEXT("SClingScriptViews")));
		Button = StaticCastSharedPtr<SButton>(Find(Source->GetContent(), TEXT("SButton"), TEXT("UECling.OpenCompileTimeline")));
		return View && Button && Button->IsEnabled();
	}

	bool ShowChart()
	{
		Button->SimulateClick();
		auto Tab = Tabs->FindExistingLiveTab(ClingCompileTimeline::AssetTabId);
		if (!Tab || !Tab->IsForeground() || Tab->GetTabManagerPtr() != Tabs) return false;
		Chart = Find(Tab->GetContent(), TEXT("SCompileTimeline"));
		Filter = StaticCastSharedPtr<SCheckBox>(Find(Tab->GetContent(), TEXT("SCheckBox"), TEXT("UECling.ThisScriptOnly")));
		return Chart && Filter && Filter->IsChecked();
	}

	FString Read() const
	{
		// Headless and background tabs may not be painted. Drive the visible
		// widget's normal update and read the resulting Slate text.
		Chart->Tick(FGeometry(), FSlateApplication::Get().GetCurrentTime(), 0);
		FString Text;
		CollectText(Chart.ToSharedRef(), Text);
		return Text;
	}

	bool Capture(const FString& Directory, const TCHAR* File) const
	{
		if (Directory.IsEmpty()) return true;
		auto Tab = Tabs->FindExistingLiveTab(Chart ? ClingCompileTimeline::AssetTabId : ClingScriptBlueprintSourceTabId);
		if (!Tab) return false;
		auto Window = FSlateApplication::Get().FindWidgetWindow(Tab.ToSharedRef());
		return Window && ClingViewTest::Capture(Window->GetContent(), Directory, File);
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptTimelineTest, "UECling.Compile.ScriptTimeline",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptTimelineTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingTimelineTabTest")) ||
		!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingTimelineTabTest -ClingScriptMethodTest in an isolated project."));
		return true;
	}
	using namespace ClingScriptTimelineTest;
	const FString Root = TEXT("/Temp/UECling_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8);
	FString Screens;
	FParse::Value(FCommandLine::Get(), TEXT("ClingTimelineCapture="), Screens);
	const auto Other = MakeShared<FWindow>();
	const auto Actor = MakeShared<FWindow>();
	if (!TestTrue(TEXT("Non-Actor toolkit has its own timeline"), Other->Open(Root / TEXT("Objects"), false) && Other->ShowChart()) ||
		!TestTrue(TEXT("Actor toolkit has a source button"), Actor->Open(Root / TEXT("Actors"), true))) return false;
	const FName GlobalId(TEXT("UEClingCompileTimeline"));
	const auto Global = FGlobalTabmanager::Get()->FindExistingLiveTab(GlobalId);
	if (!TestTrue(TEXT("Source tab with timeline entry"), Actor->Capture(Screens, TEXT("entry.png"))) ||
		!TestTrue(TEXT("Actor button opens a separate dock"), Actor->ShowChart() && Actor->Chart != Other->Chart &&
			Actor->Tabs != Other->Tabs)) return false;
	auto Original = Actor->Tabs->FindExistingLiveTab(ClingCompileTimeline::AssetTabId);
	if (!TestTrue(TEXT("Second click focuses existing tab"), Actor->ShowChart() &&
		Original == Actor->Tabs->FindExistingLiveTab(ClingCompileTimeline::AssetTabId))) return false;
	if (!TestTrue(TEXT("Close timeline"), Original && Original->RequestCloseTab())) return false;
	// Release the test's last reference before Slate tries to reuse a singleton tab.
	Original.Reset();
	Actor->Chart.Reset();
	Actor->Filter.Reset();
	if (!TestFalse(TEXT("Closed tab is gone"), Actor->Tabs->FindExistingLiveTab(ClingCompileTimeline::AssetTabId).IsValid()) ||
		!TestTrue(TEXT("Return to source"), Actor->Tabs->TryInvokeTab(ClingScriptBlueprintSourceTabId).IsValid()) ||
		!TestTrue(TEXT("Reopen closed tab from source"), Actor->ShowChart()) ||
		!TestTrue(TEXT("Global tab unaffected"), Global == FGlobalTabmanager::Get()->FindExistingLiveTab(GlobalId))) return false;

	auto Submit = [](FWindow& Editor)
	{
		if (!Editor.Tabs->TryInvokeTab(ClingScriptBlueprintSourceTabId)) return false;
		return Editor.View->StartDocumentCompile(true) && Editor.View->PendingCompile && Editor.ShowChart();
	};
	if (!TestTrue(TEXT("Start a real actor build, then switch away from source"), Submit(*Actor))) return false;
	const FString First = Actor->Read();
	const bool bSawRunning = First.Contains(Actor->Asset->GetPathName()) &&
		(First.Contains(TEXT("running")) || First.Contains(TEXT("编译中")));
	TestTrue(TEXT("First timeline tick sees the pending job without waiting for historical records"), bSawRunning);
	AddCommand(new FFunctionLatentCommand([this, Actor, Other, Submit, Screens, Phase = 0, bSawRunning,
		Deadline = FPlatformTime::Seconds() + 120.]() mutable
	{
		const FString A = Actor->Read();
		const FString B = Other->Read();
		if (FPlatformTime::Seconds() > Deadline)
		{
			AddError(FString::Printf(TEXT("Waiting for timeline phase %d. Actor %s, object %s"), Phase, *A.Left(350), *B.Left(350)));
			return true;
		}
		const FString ActorPath = Actor->Asset->GetPathName();
		const FString OtherPath = Other->Asset->GetPathName();
		auto Complete = [](const FString& Text)
		{
			return (Text.Contains(TEXT("Publish and refresh")) || Text.Contains(TEXT("发布并刷新"))) &&
				(Text.Contains(TEXT("Total   ")) || Text.Contains(TEXT("总耗时   ")));
		};
		if (Phase == 0)
		{
			if (Actor->View->PendingCompile || !A.Contains(ActorPath) || !Complete(A)) return false;
			int32 Value = 0;
			if (!TestTrue(TEXT("Actor published with timeline in foreground"), Actor->Asset->GeneratedClass &&
				Actor->Asset->InvokeNamedMethod(Actor->Asset->GeneratedClass->GetDefaultObject(), TEXT("Score"), 7, Value) && Value == 37) ||
				!TestTrue(TEXT("Same name in another package stays empty"), !B.Contains(ActorPath)) ||
				!TestTrue(TEXT("Capture completed build"), Actor->Capture(Screens, TEXT("timeline.png"))) ||
				!TestTrue(TEXT("Compile the second script"), Submit(*Other))) return true;
			++Phase;
			return false;
		}
		if (Other->View->PendingCompile || !B.Contains(OtherPath) || !Complete(B)) return false;
		if (!TestTrue(TEXT("A later build must not displace another asset's record"), A.Contains(ActorPath) && !A.Contains(OtherPath))) return true;
		if (Phase == 1)
		{
			Actor->Filter->ToggleCheckedState();
			if (!TestTrue(TEXT("Project scope follows latest, with no second tab"), !Actor->Filter->IsChecked() &&
				Actor->Read().Contains(OtherPath))) return true;
			Actor->Filter->ToggleCheckedState();
			++Phase;
			return false;
		}
		AddInfo(FString::Printf(TEXT("SBP timeline: two toolkits, same short name, distinct targets, reopen, scope round trip, Score(7)=37, live=%d"), bSawRunning));
		return true;
	}));
	return true;
}
#endif
