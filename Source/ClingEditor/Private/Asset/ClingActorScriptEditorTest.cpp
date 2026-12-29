#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingViewTestUtils.h"
#include "Asset/SClingScriptViews.h"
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
#include "Asset/SClingScriptBasePage.h"
#include "Widgets/Input/SSearchBox.h"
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
#include "SlateWidgets/ClingCodeEditor.h"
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

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptClassOptionsTest, "UECling.ScriptBlueprint.ClassOptions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptClassOptionsTest::RunTest(const FString&)
{
	using Doc = FClingScriptDocument;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	auto NewScript = [Factory](UClass* Parent)
	{
		Factory->ParentClass = Parent;
		return Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(), GetTransientPackage(),
			MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), TEXT("BP_ClassOptions")),
			RF_Transient | RF_Transactional, nullptr, GWarn));
	};
	TStrongObjectPtr<UClingScriptBlueprint> BP(NewScript(AActor::StaticClass()));
	TStrongObjectPtr<UClingScriptBlueprint> Object(NewScript(UObject::StaticClass()));
	if (!TestTrue(TEXT("Create Actor and UObject fixtures"), BP.IsValid() && Object.IsValid())) return false;
	const FString Empty = BP->MethodDocument;
	const FString Options = TEXT("UCLASS(Abstract, /* UI */ Blueprintable, BlueprintType, NotPlaceable, meta=(DisplayName=\"Ability Base\", ToolTip=\"Shared ability\"))");
	const FString Decorated = Empty.Replace(TEXT("UCLASS()"), *Options);
	FString Error;
	Doc Parsed;
	TestTrue(TEXT("Empty declaration remains valid"), Doc::Parse(*BP, Empty, Parsed, Error));
	TestTrue(TEXT("Read class options and comments"), Doc::Parse(*BP, Decorated, Parsed, Error) && Parsed.bAbstract &&
		Parsed.bBlueprintable && Parsed.Placement == TEXT("NotPlaceable") && Parsed.DisplayName == TEXT("Ability Base"));
	for (const TCHAR* Bad : {TEXT("Abstract, Abstract"), TEXT("Placeable, NotPlaceable"), TEXT("Blueprintable, NotBlueprintable"),
		TEXT("MissingSpecifier"), TEXT("meta=(NoSuchKey=Foo)"), TEXT("meta=(DisplayName=X,DisplayName=Y)"), TEXT("BlueprintType,")})
	{
		const FString Source = Empty.Replace(TEXT("UCLASS()"), *FString::Printf(TEXT("UCLASS(%s)"), Bad));
		TestTrue(FString::Printf(TEXT("Reject %s"), Bad), !Doc::Parse(*BP, Source, Parsed, Error) && Error.StartsWith(TEXT("Line ")));
	}
	TestFalse(TEXT("Non-Actor placement"), Doc::Parse(*Object,
		Object->MethodDocument.Replace(TEXT("UCLASS()"), TEXT("UCLASS(Placeable)")), Parsed, Error));
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")) &&
		!FParse::Param(FCommandLine::Get(), TEXT("ClingWorkflowWithFiles"))) return true;
	auto Apply = [&](const FString& Code)
	{
		Doc::SetDraft(*BP, Code);
		if (!Doc::Compile(*BP, Error)) { AddError(Error); return false; }
		return true;
	};
	auto HasOptions = [&]
	{
		if (!BP->bGenerateAbstractClass || !BP->GeneratedClass || !BP->SkeletonGeneratedClass) return false;
		for (UClass* Type : {BP->GeneratedClass.Get(), BP->SkeletonGeneratedClass.Get()})
		{
			if (!Type->HasAllClassFlags(CLASS_Abstract | CLASS_NotPlaceable) ||
				!Type->GetBoolMetaData(TEXT("IsBlueprintBase")) || !Type->GetBoolMetaData(TEXT("BlueprintType")) ||
				Type->GetMetaData(TEXT("DisplayName")) != TEXT("Ability Base") || Type->GetMetaData(TEXT("ToolTip")) != TEXT("Shared ability")) return false;
		}
		return true;
	};
	if (!Apply(Decorated) || !TestTrue(TEXT("Generated class and skeleton receive class options"), HasOptions())) return false;
	FKismetEditorUtilities::CompileBlueprint(BP.Get(), EBlueprintCompileOptions::SkipSave);
	TestTrue(TEXT("Plain Kismet recompile keeps accepted flags"), HasOptions());
	TestTrue(TEXT("Can derive a standard Blueprint"), FKismetEditorUtilities::CanCreateBlueprintOfClass(BP->GeneratedClass));
	auto* Child = FKismetEditorUtilities::CreateBlueprint(BP->GeneratedClass, GetTransientPackage(),
		MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("BP_ConcreteAbility")), BPTYPE_Normal,
		UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
	TestTrue(TEXT("Concrete child of abstract script Actor"), Child && Child->GeneratedClass &&
		Child->GeneratedClass->GetSuperClass() == BP->GeneratedClass && !Child->GeneratedClass->HasAnyClassFlags(CLASS_Abstract));
	const FGuid Published = BP->MethodRevision;
	Doc::SetDraft(*BP, Empty.Replace(TEXT("public:"), TEXT("public:\n int32 Broken() { return ClingMissingValueForClassTest; }")));
	TestTrue(TEXT("Failed C++ keeps published flags and source"), !Doc::Compile(*BP, Error) && !Error.IsEmpty() &&
		HasOptions() && BP->MethodRevision == Published && BP->MethodDocument == Decorated && BP->bHasMethodDraft);
	if (!Apply(Empty)) return false;
	TestTrue(TEXT("Removing specifiers clears class overrides"), !BP->bGenerateAbstractClass &&
		!BP->GeneratedClass->HasAnyClassFlags(CLASS_Abstract | CLASS_NotPlaceable) &&
		!BP->GeneratedClass->HasMetaData(TEXT("IsBlueprintBase")) && BP->GeneratedClass->GetMetaData(TEXT("DisplayName")).IsEmpty());
	if (GEditor->Trans && FApp::IsUnattended() && FParse::Param(FCommandLine::Get(), TEXT("ClingWorkflowUndo")))
	{
		TestTrue(TEXT("Undo class-only edit"), GEditor->UndoTransaction() && HasOptions());
		TestTrue(TEXT("Redo class-only edit"), GEditor->RedoTransaction() && !BP->GeneratedClass->HasAnyClassFlags(CLASS_Abstract | CLASS_NotPlaceable));
	}
	TestTrue(TEXT("Non-Actor asset still uses the script editor"), !FClingActorScriptEditor::Supports(*Object));
	Object->BlueprintDisplayName = TEXT("User display name");
	Object->BlueprintDescription = TEXT("Handwritten description");
	Doc::SetDraft(*Object, Object->MethodDocument + TEXT("\n"));
	TestTrue(TEXT("An existing Blueprint keeps unowned settings"), Doc::Compile(*Object, Error) &&
		Object->BlueprintDisplayName == TEXT("User display name") && Object->BlueprintDescription == TEXT("Handwritten description"));
	AddInfo(TEXT("CLASS_OPTIONS class_only=1 kismet=1 rollback=1"));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingInlineActorTest, "UECling.ScriptBlueprint.InlineActor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingInlineActorTest::RunTest(const FString&)
{
	using namespace ClingActorTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")) &&
		!FParse::Param(FCommandLine::Get(), TEXT("ClingWorkflowWithFiles"))) return true;
	FString Path, Screens;
	const bool bDisk = FParse::Value(FCommandLine::Get(), TEXT("ClingInlineActorAsset="), Path);
	if (bDisk && (!FApp::IsUnattended() || !Path.StartsWith(TEXT("/Game/ClingInline_")) ||
		!FPackageName::IsValidLongPackageName(Path))) return false;
	if (!bDisk) Path = TEXT("/Game/ClingInline_") + FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT("/BP_Inline");
	const bool bReload = bDisk && FPackageName::DoesPackageExist(Path);
	auto* BP = bReload ? LoadObject<UClingScriptBlueprint>(nullptr, *(Path + TEXT(".") + FPackageName::GetShortName(Path)))
		: Create(AActor::StaticClass(), Path);
	if (!TestTrue(TEXT("New Actor assets are eligible without a file parent"), BP && BP->bNativeMethod &&
		BP->NativeScriptHeader.IsEmpty() && BP->SimpleConstructionScript && FClingActorScriptEditor::Supports(*BP))) return false;
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!Editors->OpenEditorForAsset(BP, EToolkitMode::Standalone, nullptr, false)) return false;
	bool bClose = true;
	ON_SCOPE_EXIT { if (bClose) Editors->CloseAllEditorsForAsset(BP); };
	auto* Instance = Editors->FindEditorForAsset(BP, false);
	if (!TestTrue(TEXT("Inline Actor toolkit"), Instance && Instance->GetEditorName() == TEXT("ClingActorScriptEditor"))) return false;
	auto* Ed = static_cast<FClingActorScriptEditor*>(Instance);
	auto Tree = Ed->GetSubobjectEditor();
	auto Tabs = Ed->GetTabManager();
	if (!TestTrue(TEXT("Native tree, viewport, details, defaults and inline source without graph or shared files"),
		Tree && Tree->IsEditingAllowed() && Ed->GetSubobjectViewport().IsValid() && Tabs &&
		Tabs->FindExistingLiveTab(FBlueprintEditorTabs::ConstructionScriptEditorID) &&
		Tabs->FindExistingLiveTab(FBlueprintEditorTabs::SCSViewportID) && Tabs->HasTabSpawner(FBlueprintEditorTabs::DetailsID) &&
		Tabs->HasTabSpawner(FBlueprintEditorTabs::DefaultEditorID) && !Tabs->HasTabSpawner(TEXT("ClingActorSharedSource")) &&
		!Tabs->HasTabSpawner(TEXT("ClingScriptParentProperties")) && !Tabs->HasTabSpawner(FBlueprintEditorTabs::GraphEditorID) &&
		!Tabs->HasTabSpawner(FBlueprintEditorTabs::MyBlueprintID) && Ed->OpenInlineSource().IsValid())) return false;
	const FString Source = TEXT("#include \"CoreMinimal.h\"\n\nUCLASS(Blueprintable, BlueprintType, NotPlaceable, meta=(DisplayName=\"Signal Beacon\"))\n")
		TEXT("class AScript : public AActor\n{\n\tGENERATED_BODY()\npublic:\n")
		TEXT("\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tint32 Power = 12;\n\n")
		TEXT("\tUFUNCTION(BlueprintCallable)\n\tint32 Amplify(int32 Input)\n\t{\n")
		TEXT("\t\tif (!Cube || !Sphere || Sphere->GetAttachParent() != Cube.Get()) return -1;\n")
		TEXT("\t\tSphere->SetSphereRadius(Input * Power);\n\t\treturn Input * Power;\n\t}\n};\n");
	if (!bReload)
	{
		FString Error;
		if (!AddComponents(*BP, *Tree, Error)) { AddError(TEXT("SCS components: ") + Error); return false; }
		// Drive the visible source editor. Writing the asset behind the panel's
		// back would leave its initial empty member list on screen.
		auto View = Ed->OpenInlineSource();
		if (!View) return false;
		View->SwitchTo(SClingScriptViews::EView::Text);
		if (!View->Code) return false;
		const auto Compile = FInputBindingManager::Get().FindCommandInContext(TEXT("FullBlueprintEditor"), TEXT("Compile"));
		auto CompileFromToolbar = [&]
		{
			return Compile && Ed->GetToolkitCommands()->TryExecuteAction(Compile.ToSharedRef());
		};
		View->Code->SetText(FText::FromString(Source.Replace(TEXT("UCLASS("), TEXT("UCLASS(Abstract, "))));
		if (!TestTrue(TEXT("Compile an abstract Actor in the open components editor"), CompileFromToolbar() &&
			BP->GeneratedClass && BP->GeneratedClass->HasAnyClassFlags(CLASS_Abstract) && !BP->bHasMethodDraft)) return false;
		const FGuid Accepted = BP->MethodRevision;
		View->Code->SetText(FText::FromString(Source.Replace(TEXT("Blueprintable,"), TEXT("Misspelled,"))));
		if (!TestTrue(TEXT("Bad class draft leaves the last usable class in place"), CompileFromToolbar() &&
			BP->bHasMethodDraft && BP->MethodRevision == Accepted && BP->GeneratedClass->HasAnyClassFlags(CLASS_Abstract))) return false;
		View->Code->SetText(FText::FromString(Source));
		if (!TestTrue(TEXT("Toolbar published the repaired draft"), CompileFromToolbar() && !BP->bHasMethodDraft &&
			BP->MethodDocument == Source && !BP->GeneratedClass->HasAnyClassFlags(CLASS_Abstract))) return false;
		if (!TestTrue(TEXT("The next toolbar compile runs Kismet"), CompileFromToolbar() && BP->Status != BS_Error)) return false;
		const auto* Method = View->Doc.Find(TEXT("Amplify"));
		if (!TestNotNull(TEXT("Method parsed from the source editor"), Method)) return false;
		View->JumpTo(Method->Line - 1, 0);
		View->SwitchTo(SClingScriptViews::EView::Members);
		if (!TestTrue(TEXT("Authored members and generated component access share the open editor"),
			View->Doc.Find(TEXT("Power")) && View->Selected == TEXT("Amplify") && View->Code &&
			View->Code->GetText().ToString().Contains(TEXT("Sphere->SetSphereRadius(Input * Power)")))) return false;
	}
	if (!TestTrue(TEXT("Class settings after native compile or reload"), BP->GeneratedClass &&
		BP->GeneratedClass->HasAnyClassFlags(CLASS_NotPlaceable) && BP->GeneratedClass->GetBoolMetaData(TEXT("IsBlueprintBase")) &&
		BP->GeneratedClass->GetMetaData(TEXT("DisplayName")) == TEXT("Signal Beacon") && BP->MethodDocument == Source)) return false;
	FString ExpectedCompiler;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingExpectedCompiler="), ExpectedCompiler))
		TestTrue(TEXT("Inline actor selected the expected compiler"), BP->GetCompilerLabel().StartsWith(ExpectedCompiler));
	AddInfo(BP->GetCompilerLabel() + TEXT(" ") + BP->GetCompilerDetail());
	auto* Sphere = NodeOf<USphereComponent>(*BP);
	auto* Mesh = NodeOf<UStaticMeshComponent>(*BP);
	Tree->UpdateTree();
	if (!TestTrue(TEXT("SCS hierarchy survives script compile"), Mesh && Sphere && Mesh->GetChildNodes().Contains(Sphere) &&
		Tree->FindSlateNodeForObject(Sphere->ComponentTemplate))) return false;
	Tabs->TryInvokeTab(FBlueprintEditorTabs::SCSViewportID);
	Ed->UpdateSubobjectPreview(true);
	auto* World = GEditor->GetEditorWorldContext().World();
	FActorSpawnParameters Spawn;
	Spawn.ObjectFlags |= RF_Transient;
	auto* Actor = World ? World->SpawnActor<AActor>(BP->GeneratedClass, Spawn) : nullptr;
	if (!TestNotNull(TEXT("Spawn Actor from compiled script"), Actor)) return false;
	int32 Result = 0;
	const bool bExecuted = BP->InvokeNamedMethod(Actor, TEXT("Amplify"), 3, Result);
	const auto* Part = Actor->FindComponentByClass<USphereComponent>();
	TestTrue(TEXT("Actor runs script with its default and components"), bExecuted && Result == 36 && Part && Part->GetUnscaledSphereRadius() == 36.f &&
		Part->GetAttachParent() == Actor->FindComponentByClass<UStaticMeshComponent>());
	Actor->Destroy();
	if (bDisk && !bReload)
	{
		const auto Save = FInputBindingManager::Get().FindCommandInContext(TEXT("AssetEditor"), TEXT("SaveAsset"));
		TGuardValue<bool> ScriptedSave(GIsRunningUnattendedScript, true);
		if (!TestTrue(TEXT("Save inline Actor from its actual editor"), Save &&
			Ed->GetToolkitCommands()->TryExecuteAction(Save.ToSharedRef()) && FPackageName::DoesPackageExist(Path) &&
			!BP->GetOutermost()->IsDirty())) return false;
	}
	FParse::Value(FCommandLine::Get(), TEXT("ClingInlineCapture="), Screens);
	bClose = false;
	AddCommand(new FFunctionLatentCommand([this, BP = TWeakObjectPtr<UClingScriptBlueprint>(BP), Editors, Instance, Screens, bReload, bDisk, Frames=0]() mutable
	{
		if (++Frames < 8) return false;
		if (!BP.IsValid() || Editors->FindEditorForAsset(BP.Get(), false) != Instance)
		{
			AddError(TEXT("Lost inline editor")); return true;
		}
		ON_SCOPE_EXIT { if (!bDisk) BP->GetOutermost()->SetDirtyFlag(false); Editors->CloseAllEditorsForAsset(BP.Get()); };
		auto* Ed = static_cast<FClingActorScriptEditor*>(Instance);
		auto* Preview = Ed->GetPreviewActor();
		TestTrue(TEXT("Live preview has both components"), Preview && Preview->FindComponentByClass<UStaticMeshComponent>() &&
			Preview->FindComponentByClass<USphereComponent>());
		if (!Screens.IsEmpty())
		{
			auto Window = FSlateApplication::Get().FindWidgetWindow(Ed->GetSubobjectEditor().ToSharedRef());
			TestTrue(TEXT("Preview capture"), Window && ClingViewTest::Capture(Window->GetContent(), Screens, TEXT("viewport.png")));
			auto View = Ed->OpenInlineSource();
			if (!TestTrue(TEXT("Inline editor ready for capture"), Window && View)) return true;
			TestTrue(TEXT("Member capture"), ClingViewTest::Capture(Window->GetContent(), Screens, TEXT("members.png")));
			View->SwitchTo(SClingScriptViews::EView::Text);
			TestTrue(TEXT("Inline capture"), ClingViewTest::Capture(Window->GetContent(), Screens, TEXT("source.png")));
			View->SwitchTo(SClingScriptViews::EView::Base);
			if (!View->BasePage) return false;
			View->BasePage->Filter->SetText(INVTEXT("Tick"));
			const int32 Method = View->BasePage->Source.Methods.IndexOfByPredicate([](const auto& Row) { return Row.Signature.Name == TEXT("Tick"); });
			if (!TestTrue(TEXT("Actor Tick in the base class page"), Method != INDEX_NONE)) return false;
			View->BasePage->Reveal(Method);
			TestTrue(TEXT("Base class capture"), ClingViewTest::Capture(Window->GetContent(), Screens, TEXT("base.png")));
			View->SwitchTo(SClingScriptViews::EView::Text);
			View->SetLevel(SClingScriptViews::ELevel::Expanded);
			TestTrue(TEXT("Expanded capture"), View->Level == SClingScriptViews::ELevel::Expanded &&
				ClingViewTest::Capture(Window->GetContent(), Screens, TEXT("expanded.png")));
		}
		AddInfo(FString::Printf(TEXT("INLINE_ACTOR reload=%d preview=%d path=%s"), bReload, Preview != nullptr, *BP->GetPathName()));
		return true;
	}));
	return true;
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
	// Unlike the inline Actor test, this fixture needs a file script parent.
	// A fresh project may still be compiling its first generation in the background.
	if (!TestTrue(TEXT("File script types ready for the Actor fixture"), ClingFileScripts::EnsureStartupTypes()))
		return false;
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
