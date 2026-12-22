#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingViewTestUtils.h"
#include "BlueprintEditorModes.h"
#include "BlueprintEditorTabs.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptBlueprint.h"
#include "Components/SphereComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Editor/Transactor.h"
#include "EditorViewportClient.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Framework/Commands/GenericCommands.h"
#include "Framework/Commands/InputBindingManager.h"
#include "Framework/Docking/TabManager.h"
#include "GameFramework/Actor.h"
#include "IDetailsView.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "SKismetInspector.h"
#include "SSubobjectEditor.h"
#include "SubobjectDataSubsystem.h"
#include "SubobjectEditorMenuContext.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "ToolMenus.h"
#include "UObject/StrongObjectPtr.h"
#include "Widgets/Docking/SDockTab.h"

namespace ClingActorTest
{
const FVector Offset(90, 0, 45);
const FVector Move(20, 0, 0);

UClingScriptBlueprint* Create(UClass* Parent, const FString& Path)
{
	if (!Parent || FindPackage(nullptr, *Path) || FPackageName::DoesPackageExist(Path)) return nullptr;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = Parent;
	return Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		CreatePackage(*Path), FName(*FPackageName::GetShortName(Path)), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
}

template<typename T>
USCS_Node* NodeOf(UBlueprint& Asset)
{
	for (USCS_Node* Node : Asset.SimpleConstructionScript->GetAllNodes())
		if (Node && Cast<T>(Node->ComponentTemplate)) return Node;
	return nullptr;
}

bool CheckActor(AActor* Actor)
{
	if (!Actor) return false;
	auto* Mesh = Actor->FindComponentByClass<UStaticMeshComponent>();
	auto* Sphere = Actor->FindComponentByClass<USphereComponent>();
	bool bHasScore = false;
	for (auto* Component : Actor->GetComponents())
		if (Component && Component->GetClass()->GetFName() == TEXT("ScriptScoreComponent")) bHasScore = true;
	return bHasScore && Mesh && Mesh->GetStaticMesh() && Mesh->GetStaticMesh()->GetName() == TEXT("Cube") &&
		Sphere && Sphere->GetAttachParent() == Mesh && Sphere->GetRelativeLocation().Equals(Offset);
}

bool AddComponents(UClingScriptBlueprint& Asset, SSubobjectEditor& Tree, FString& Error)
{
	auto* Data = USubobjectDataSubsystem::Get();
	auto* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!Data || !Cube) return false;
	FText Reason;
	FAddNewSubobjectParams Params;
	Params.ParentHandle = Tree.GetObjectContextHandle();
	Params.BlueprintContext = &Asset;
	Params.NewClass = UStaticMeshComponent::StaticClass();
	Params.AssetOverride = Cube;
	auto MeshHandle = Data->AddNewSubobject(Params, Reason);
	if (!MeshHandle.IsValid()) { Error = Reason.ToString(); return false; }
	Tree.UpdateTree();
	auto* MeshNode = NodeOf<UStaticMeshComponent>(Asset);
	auto Entry = MeshNode ? Tree.FindSlateNodeForObject(MeshNode->ComponentTemplate) : nullptr;
	if (!Entry) return false;
	Params.ParentHandle = Entry->GetDataHandle();
	Params.NewClass = USphereComponent::StaticClass();
	Params.AssetOverride = nullptr;
	if (!Data->AddNewSubobject(Params, Reason).IsValid()) { Error = Reason.ToString(); return false; }
	auto* Node = NodeOf<USphereComponent>(Asset);
	auto* Template = Node ? Cast<USphereComponent>(Node->ComponentTemplate) : nullptr;
	if (!Template) return false;
	Template->Modify();
	Template->SetRelativeLocation(Offset - Move);
	FBlueprintEditorUtils::MarkBlueprintAsModified(&Asset);
	return true;
}

// Go through the actual SCS preview client, including its transaction.
// This requires no private Kismet headers and exercises the transform gizmo's path.
bool MoveAndUndo(FClingActorScriptEditor& Ed, UBlueprint& Asset)
{
	auto* Preview = Ed.GetPreviewActor();
	if (!Preview || !GEditor->Trans) return false;
	for (auto* Client : GEditor->GetAllViewportClients())
	{
		if (!Client || !Client->Viewport || Client->GetWorld() != Preview->GetWorld()) continue;
		Client->SetWidgetMode(UE::Widget::WM_Translate);
		if (Client->GetWidgetMode() != UE::Widget::WM_Translate) continue;
		auto IsAt = [&](const FVector& Where)
		{
			auto* Node = NodeOf<USphereComponent>(Asset);
			auto* Component = Node ? Cast<USphereComponent>(Node->ComponentTemplate) : nullptr;
			return Component && Component->GetRelativeLocation().Equals(Where);
		};
		if (!IsAt(Offset - Move)) return false;
		const int32 Before = GEditor->Trans->GetQueueLength() - GEditor->Trans->GetUndoCount();
		FVector Delta = Move, Scale = FVector::ZeroVector;
		FRotator Rotation = FRotator::ZeroRotator;
		Client->TrackingStarted(FInputEventState(Client->Viewport, EKeys::LeftMouseButton, IE_Pressed), true, false);
		const bool bMoved = Client->InputWidgetDelta(Client->Viewport, EAxisList::X, Delta, Rotation, Scale);
		Client->TrackingStopped();
		if (!bMoved || !IsAt(Offset) || GEditor->Trans->GetQueueLength() - GEditor->Trans->GetUndoCount() != Before + 1)
			return false;
		return Ed.GetToolkitCommands()->TryExecuteAction(FGenericCommands::Get().Undo.ToSharedRef()) && IsAt(Offset - Move) &&
			Ed.GetToolkitCommands()->TryExecuteAction(FGenericCommands::Get().Redo.ToSharedRef()) && IsAt(Offset);
	}
	return false;
}

bool CheckStockMenu(const FString& Path)
{
	if (FindPackage(nullptr, *Path) || FPackageName::DoesPackageExist(Path)) return false;
	auto* Asset = FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), CreatePackage(*Path),
		FName(*FPackageName::GetShortName(Path)), BPTYPE_Normal, UBlueprint::StaticClass(),
		UBlueprintGeneratedClass::StaticClass(), TEXT("ClingCheckStockEditor"));
	if (!Asset) return false;
	auto Editor = MakeShared<FBlueprintEditor>();
	Editor->InitBlueprintEditor(EToolkitMode::Standalone, nullptr, {Asset}, false);
	ON_SCOPE_EXIT { Editor->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed); };
	auto Tree = Editor->GetSubobjectEditor();
	if (!Tree) return false;
	auto Root = Tree->GetSceneRootNode();
	if (!Root) return false;
	Tree->SelectNodeFromHandle(Root->GetDataHandle(), false);
	auto* Context = NewObject<USubobjectEditorMenuContext>();
	Context->SubobjectEditor = Tree;
	auto* Menu = UToolMenus::Get()->GenerateMenu(TEXT("Kismet.SubobjectEditorContextMenu"), FToolMenuContext(Context));
	const auto* Section = Menu ? Menu->FindSection(TEXT("BlueprintSCS")) : nullptr;
	const auto AddGraph = FInputBindingManager::Get().FindCommandInContext(TEXT("BlueprintEditor"), TEXT("AddNewEventGraph"));
	return Section && !Section->Blocks.IsEmpty() && (!Section->Visibility.IsSet() || Section->Visibility.Get().IsVisible()) &&
		AddGraph && Editor->GetToolkitCommands()->IsActionMapped(AddGraph);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingActorScriptEditorTest, "UECling.FileScripts.ActorComponents",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingActorScriptEditorTest::RunTest(const FString&)
{
	using namespace ClingActorTest;
	FString Path;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingActorAsset="), Path))
	{
		AddInfo(TEXT("Use -ClingActorAsset=/Game/ClingViewport_<id>/BP_Test [-ClingActorCreate] in a disposable ScoreBoard fixture."));
		return true;
	}
	if (!FApp::IsUnattended() || !Path.StartsWith(TEXT("/Game/ClingViewport_")) ||
		!FPackageName::IsValidLongPackageName(Path)) return false;
	const bool bCreate = FParse::Param(FCommandLine::Get(), TEXT("ClingActorCreate"));
	const FString Package = ClingFileScripts::GetStartupPackage().ToString();
	auto Native = [&](const TCHAR* Type) { return ClingFileScripts::FindLatestClass(Package + TEXT(".") + Type); };
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!Editors) return false;

	if (FParse::Param(FCommandLine::Get(), TEXT("ClingActorCheckPlain")))
	{
		for (const TCHAR* Name : {TEXT("ScriptPlainSettings"), TEXT("ScriptPlainComponent")})
		{
			TStrongObjectPtr<UClingScriptBlueprint> Other(Create(Native(Name), Path + TEXT("_") + Name));
			if (!TestTrue(TEXT("Non-Actor file parent"), Other.IsValid() && !Other->NativeScriptHeader.IsEmpty() &&
				!FClingActorScriptEditor::Supports(*Other) && Editors->OpenEditorForAsset(Other.Get(), EToolkitMode::Standalone, nullptr, false))) return false;
			auto* Instance = Editors->FindEditorForAsset(Other.Get(), false);
			TestTrue(TEXT("Non-Actors only use the source/defaults toolkit"), Instance &&
				Instance->GetEditorName() == TEXT("ClingTypedScriptEditor"));
			Editors->CloseAllEditorsForAsset(Other.Get());
			AddInfo(FString::Printf(TEXT("ACTOR_EDITOR plain=%s"), Name));
		}
	}
	UClass* Parent = Native(TEXT("ScriptScoreBoard"));
	auto* BP = bCreate ? Create(Parent, Path) : LoadObject<UClingScriptBlueprint>(nullptr, *(Path + TEXT(".") + FPackageName::GetShortName(Path)));
	if (!TestTrue(TEXT("Actor asset with a native script parent"), BP && Parent && BP->ParentClass == Parent &&
		BP->SimpleConstructionScript && FClingActorScriptEditor::Supports(*BP) &&
		Editors->OpenEditorForAsset(BP, EToolkitMode::Standalone, nullptr, false))) return false;
	bool bClose = true;
	ON_SCOPE_EXIT { if (bClose) Editors->CloseAllEditorsForAsset(BP); };
	auto* Instance = Editors->FindEditorForAsset(BP, false);
	if (!TestTrue(TEXT("Actor editor"), Instance && Instance->GetEditorName() == TEXT("ClingActorScriptEditor"))) return false;
	auto* Ed = static_cast<FClingActorScriptEditor*>(Instance);
	const auto Tree = Ed->GetSubobjectEditor();
	const auto Tabs = Ed->GetTabManager();
	if (!TestTrue(TEXT("UE component tree and viewport available"), Tabs && Tree && Tree->IsEditingAllowed() &&
		Tree->GetBlueprint() == BP && Ed->GetSubobjectViewport().IsValid())) return false;
	Ed->SetCurrentMode(FBlueprintEditorApplicationModes::StandardBlueprintEditorMode);
	TestTrue(TEXT("No graph workflow or My Blueprint"), Ed->GetCurrentMode() == FBlueprintEditorApplicationModes::BlueprintComponentsMode &&
		!Tabs->HasTabSpawner(FBlueprintEditorTabs::MyBlueprintID) && !Tabs->HasTabSpawner(FBlueprintEditorTabs::GraphEditorID));
	const auto AddGraph = FInputBindingManager::Get().FindCommandInContext(TEXT("BlueprintEditor"), TEXT("AddNewEventGraph"));
	TestTrue(TEXT("No event graph keyboard shortcut"), AddGraph && !Ed->GetToolkitCommands()->IsActionMapped(AddGraph));
	const auto Components = Tabs->TryInvokeTab(FBlueprintEditorTabs::ConstructionScriptEditorID);
	const auto View = Tabs->TryInvokeTab(FBlueprintEditorTabs::SCSViewportID);
	if (!TestTrue(TEXT("Native viewport, defaults, details and shared source"), View && Tabs->HasTabSpawner(TEXT("ClingActorSharedSource")) &&
		Components && Tabs->HasTabSpawner(TEXT("ClingScriptParentProperties")) &&
		Tabs->HasTabSpawner(FBlueprintEditorTabs::DefaultEditorID) && Tabs->HasTabSpawner(FBlueprintEditorTabs::DetailsID))) return false;
	if (bCreate)
	{
		FString Error;
		if (!AddComponents(*BP, *Tree, Error)) { AddError(TEXT("Cannot build component hierarchy: ") + Error); return false; }
		Ed->Compile();
		if (!TestTrue(TEXT("UE asset compile succeeds"), BP->Status != BS_Error)) return false;
	}
	Tree->UpdateTree();
	Tree->SelectRoot();
	Tabs->TryInvokeTab(FBlueprintEditorTabs::DefaultEditorID);
	auto* Sphere = NodeOf<USphereComponent>(*BP);
	auto* Mesh = NodeOf<UStaticMeshComponent>(*BP);
	auto Entry = Sphere ? Tree->FindSlateNodeForObject(Sphere->ComponentTemplate) : nullptr;
	if (!TestTrue(TEXT("Tree resolves attached sphere template"), Entry && Mesh && Mesh->GetChildNodes().Contains(Sphere))) return false;
	// Simulate a viewport component selection with the two other tabs open.
	Tabs->TryInvokeTab(FName(TEXT("ClingScriptParentProperties")));
	Tree->SelectNodeFromHandle(Entry->GetDataHandle(), false);
	TestTrue(TEXT("Viewport component selection also reveals the tree"), Components->IsForeground());
	TestTrue(TEXT("Component selection"), Tree->GetSelectedHandles().Contains(Entry->GetDataHandle()));
	const auto DetailsTab = Tabs->FindExistingLiveTab(FBlueprintEditorTabs::DetailsID);
	TestTrue(TEXT("Component selection surfaces Details over Asset Defaults"), DetailsTab && DetailsTab->IsForeground());
	Ed->UpdateSubobjectPreview(true);
	if (!TestNotNull(TEXT("Selected component has a live preview"), Ed->GetPreviewActor())) return false;
	if (bCreate)
	{
		if (!TestTrue(TEXT("Viewport drag updates the template, undo and redo"), MoveAndUndo(*Ed, *BP))) return false;
		AddInfo(TEXT("ACTOR_EDITOR drag=70->90 undo=70 redo=90"));
		Tree->UpdateTree();
		auto* Moved = NodeOf<USphereComponent>(*BP);
		auto NewEntry = Moved ? Tree->FindSlateNodeForObject(Moved->ComponentTemplate) : nullptr;
		if (!NewEntry) return false;
		Tree->SelectNodeFromHandle(NewEntry->GetDataHandle(), false);
		Ed->UpdateSubobjectPreview(true);
	}
	UWorld* World = GEditor->GetEditorWorldContext().World();
	AActor* Spawned = World ? World->SpawnActor<AActor>(BP->GeneratedClass) : nullptr;
	const bool bSpawn = CheckActor(Spawned);
	if (Spawned) Spawned->Destroy();
	if (!TestTrue(TEXT("Spawned actor inherits native component and receives attached SCS components"), bSpawn)) return false;
	if (bCreate)
	{
		const auto Out = FPackageName::LongPackageNameToFilename(Path, FPackageName::GetAssetPackageExtension());
		const auto Save = FInputBindingManager::Get().FindCommandInContext(TEXT("AssetEditor"), TEXT("SaveAsset"));
		const bool bWasDirty = BP->GetOutermost()->IsDirty();
		const bool bCanSave = Save && Ed->GetToolkitCommands()->CanExecuteAction(Save.ToSharedRef());
		// Automation has no checkout dialog. Use UE's scripted save policy
		// for this single editor command, still requiring a clean, saved asset.
		TGuardValue<bool> ScriptedSave(GIsRunningUnattendedScript, true);
		const bool bSaved = bCanSave && Ed->GetToolkitCommands()->TryExecuteAction(Save.ToSharedRef());
		AddInfo(FString::Printf(TEXT("ACTOR_SAVE asset=%d command=%d enabled=%d dirty=%d ran=%d file=%d dirty_after=%d"),
			BP->IsAsset(), Save.IsValid(), bCanSave, bWasDirty, bSaved, FPaths::FileExists(Out), BP->GetOutermost()->IsDirty()));
		if (!TestTrue(TEXT("Save the new configuration through the editor"), bWasDirty && bSaved &&
			FPaths::FileExists(Out) && !BP->GetOutermost()->IsDirty())) return false;
		AddInfo(TEXT("ACTOR_EDITOR asset_compile=1 toolbar_save=1"));
	}
	FString Screens;
	FParse::Value(FCommandLine::Get(), TEXT("ClingActorCapture="), Screens);
	bClose = false;
	AddCommand(new FFunctionLatentCommand([this, BP = TWeakObjectPtr<UClingScriptBlueprint>(BP), Editors, Instance, Screens, bCreate, Frames = 0]() mutable
	{
		if (++Frames < 6) return false;
		if (!BP.IsValid() || Editors->FindEditorForAsset(BP.Get(), false) != Instance)
		{
			AddError(TEXT("Lost actor configuration editor"));
			return true;
		}
		ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(BP.Get()); };
		auto* Toolkit = static_cast<FClingActorScriptEditor*>(Instance);
		auto Panel = Toolkit->GetSubobjectEditor();
		const auto Inspector = Toolkit->GetInspector();
		// NullRHI does not paint the tab. SKismetInspector defers the tree's
		// real selection until its next tick. Do not inject a selection here.
		if (FParse::Param(FCommandLine::Get(), TEXT("NullRHI")))
			Inspector->Tick(Inspector->GetCachedGeometry(), FSlateApplication::Get().GetCurrentTime(), 0.0f);
		const auto PropertyView = Inspector->GetPropertyView();
		TestTrue(TEXT("Selection drives the native Details inspector"),
			PropertyView->GetSelectedObjects().ContainsByPredicate([](const auto& Object) { return Cast<USphereComponent>(Object.Get()) != nullptr; }));
		const auto& Filter = PropertyView->GetIsCustomRowVisibleDelegate();
		TestTrue(TEXT("No event shortcuts"), Filter.IsBound() && !Filter.Execute(TEXT("OnComponentBeginOverlap"), TEXT("Events")));
		auto* Preview = Toolkit->GetPreviewActor();
		TestTrue(TEXT("Native editor preview matches the placed hierarchy"), CheckActor(Preview));
		auto Table = Panel->GetDragDropTree();
		auto Position = Table->GetCachedGeometry().GetAbsolutePosition();
		FPointerEvent RightClick(0, Position, Position, TSet<FKey>(), EKeys::RightMouseButton, 0, FModifierKeysState());
		// Use the row context path. A click on empty list space clears selection.
		Table->STableViewBase::OnMouseButtonUp(Table->GetCachedGeometry(), RightClick);
		FSlateApplication::Get().DismissAllMenus();
		const FName ContextName(TEXT("Kismet.SubobjectEditorContextMenu"));
		auto* Context = NewObject<USubobjectEditorMenuContext>();
		Context->SubobjectEditor = Panel;
		auto* Menu = UToolMenus::Get()->GenerateMenu(ContextName, FToolMenuContext(Context));
		const auto* GraphActions = Menu ? Menu->FindSection(TEXT("BlueprintSCS")) : nullptr;
		const bool bHidden = GraphActions && GraphActions->Visibility.IsSet() && !GraphActions->Visibility.Get().IsVisible();
		TestTrue(TEXT("Native component menu was populated"), UToolMenus::Get()->IsMenuRegistered(ContextName) &&
			GraphActions && !GraphActions->Blocks.IsEmpty());
		TestTrue(TEXT("Graph commands hidden in the component context"), bHidden);
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingActorCheckStock")))
		{
			const bool bNormal = CheckStockMenu(BP->GetOutermost()->GetName() + TEXT("_Normal"));
			TestTrue(TEXT("Stock Actor Blueprint keeps graph commands and menu"), bNormal);
			AddInfo(FString::Printf(TEXT("ACTOR_EDITOR ordinary_blueprint_actions=%d"), bNormal));
		}
		AddInfo(FString::Printf(TEXT("ACTOR_EDITOR new=%d preview=%d spawn=1 tree=1 graph_actions_hidden=%d path=%s"),
			bCreate, CheckActor(Preview), bHidden, *BP->GetPathName()));
		if (!Screens.IsEmpty())
		{
			auto Window = FSlateApplication::Get().FindWidgetWindow(Panel.ToSharedRef());
			TestTrue(TEXT("Viewport screenshot"), Window && ClingViewTest::Capture(Window->GetContent(), Screens, TEXT("components.png")));
			const auto Source = Toolkit->GetTabManager()->TryInvokeTab(FName(TEXT("ClingActorSharedSource")));
			const auto Defaults = Toolkit->GetTabManager()->TryInvokeTab(FBlueprintEditorTabs::DefaultEditorID);
			// Both inspectors defer selection. A hidden tab may not have
			// received a normal Slate tick before this synchronous capture.
			const auto DefaultsInspector = Toolkit->GetDefaultEditor();
			DefaultsInspector->Tick(DefaultsInspector->GetCachedGeometry(), FSlateApplication::Get().GetCurrentTime(), 0.f);
			TestTrue(TEXT("Shared source screenshot"), Source && Window && ClingViewTest::Capture(Window->GetContent(), Screens, TEXT("source.png")));
			TestTrue(TEXT("Asset Defaults inspects this generated class only"), Defaults &&
				Toolkit->GetDefaultEditor()->GetPropertyView()->GetSelectedObjects().Contains(BP->GeneratedClass->GetDefaultObject()));
		}
		return true;
	}));
	return true;
}
#endif
