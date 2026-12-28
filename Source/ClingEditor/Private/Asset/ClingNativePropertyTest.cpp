#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingComponentPicker.h"
#include "Asset/ClingNativePropertyPanel.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingTypedScriptEditor.h"
#include "Asset/ClingViewTestUtils.h"
#include "BlueprintEditorTabs.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptBlueprint.h"
#include "Components/SphereComponent.h"
#include "Editor.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/World.h"
#include "Framework/Commands/GenericCommands.h"
#include "Framework/Commands/InputBindingManager.h"
#include "Framework/Docking/TabManager.h"
#include "GameFramework/Actor.h"
#include "IDetailsView.h"
#include "IDetailTreeNode.h"
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
#include "IPropertyRowGenerator.h"
#endif
#include "Kismet2/BlueprintEditorUtils.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "SKismetInspector.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/Script.h"
#include "UObject/StructOnScope.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Text/SMultiLineEditableText.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativePropertyDocumentTest, "UECling.FileScripts.NativePropertyDocument",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativePropertyDocumentTest::RunTest(const FString&)
{
	using namespace ClingNativeProperties;
	const FString Prefix = TEXT("#pragma once\r\n#include \"Tests.generated.h\"\r\n")
		TEXT("UCLASS() class UOther : public UObject { GENERATED_BODY() public: UPROPERTY() int32 Sample; };\r\n")
		TEXT("// UCLASS() class USettings : public UObject { GENERATED_BODY() };\r\n")
		TEXT("UCLASS(Blueprintable) class DEMO_API USettings final : public UObject\r\n{\r\n\tGENERATED_BODY()\r\npublic:\r\n")
		TEXT("\tvoid Run() { auto S = R\"tag(}; UPROPERTY() int32 Hidden; \")tag\"; }\r\n")
		TEXT("\tvoid Wide() { auto S = LR\"src(\"} UPROPERTY() int32 Trap;)src\"; }\r\n")
		TEXT("\t// user comment\r\n\tUPROPERTY(EditAnywhere, Category = \"Test\", meta=(ClampMin=\"0\", DisplayName=\"x,y\"))\r\n");
	const FString Tail = TEXT("; // trailing comment\r\n\tUPROPERTY() TArray<int32> Values;\r\n")
		TEXT("\tUPROPERTY() int32 Computed = Sum(10, 15);\r\n};\r\n");
	const FString Original = Prefix + TEXT("\tint32 Sample = 1") + Tail;
	FDocument Doc;
	FString Updated, Error;
	if (!TestTrue(TEXT("Find only this class"), Doc.Read(Original, TEXT("USettings")) && Doc.Fields.Num() == 3))
	{
		AddError(Doc.Error);
		return false;
	}
	FDeclaration Edit = Doc.Fields[0].Value;
	Edit.Initial = TEXT("41");
	TestTrue(TEXT("Only literal changes"), Doc.Apply(0, Edit, Updated, Error) && Updated == Prefix + TEXT("\tint32 Sample = 41") + Tail);
	Edit.Category = TEXT("Movement|Dash");
	Edit.Blueprint = TEXT("BlueprintReadOnly");
	TestTrue(TEXT("Metadata and comments preserved"), Doc.Apply(0, Edit, Updated, Error) &&
		Updated.Contains(TEXT("Category=\"Movement|Dash\", meta=(ClampMin=\"0\", DisplayName=\"x,y\")")) &&
		Updated.Contains(TEXT("// user comment")) && Updated.EndsWith(Tail));
	TestFalse(TEXT("Source-only container"), Doc.Fields[1].bEditable);
	TestFalse(TEXT("Source-only calculation"), Doc.Fields[2].bEditable);
	for (const FString& Type : Types())
	{
		FDeclaration Add;
		Add.Name = TEXT("Health");
		Add.Type = Type;
		Add.Initial = DefaultFor(Type);
		TestTrue(FString(TEXT("Round trip ")) + Type, Doc.Apply(INDEX_NONE, Add, Updated, Error) &&
			Updated.Replace(TEXT("\r\n"), TEXT("")).Find(TEXT("\n")) == INDEX_NONE && Updated.StartsWith(Prefix));
	}
	for (const TCHAR* Bad : {TEXT("sample"), TEXT("Run"), TEXT("class"), TEXT("A;"), TEXT("2Value")})
	{
		FDeclaration Add;
		Add.Name = Bad;
		TestFalse(TEXT("Invalid or duplicate identifier"), Doc.Apply(INDEX_NONE, Add, Updated, Error));
	}
	Edit.Initial = TEXT("0; int Bad = 1");
	TestFalse(TEXT("Reject a second statement"), Doc.Apply(0, Edit, Updated, Error));
	TestFalse(TEXT("Do not overwrite another class"), Doc.Read(Original, TEXT("UDeleted")));
	TestFalse(TEXT("Do not edit a broken header"), Doc.Read(Original.LeftChop(4), TEXT("USettings")));
	TestFalse(TEXT("Unknown preprocessor branch"), Doc.Read(TEXT("#if BUILD\n") + Original + TEXT("#endif\n"), TEXT("USettings")));
	return true;
}

namespace ClingPropertyTest
{
TSharedPtr<SWidget> FindWidget(TSharedPtr<SWidget> W, FName Kind)
{
	if (!W || W->GetType() == Kind) return W;
	FChildren* Children = W->GetChildren();
	for (int32 I = 0; Children && I < Children->Num(); ++I)
		if (auto Result = FindWidget(Children->GetChildAt(I), Kind)) return Result;
	return nullptr;
}

TSharedPtr<IDetailTreeNode> FindNode(const TArray<TSharedRef<IDetailTreeNode>>& Nodes, FName Key)
{
	for (const auto& Node : Nodes)
	{
		if (Node->GetNodeName() == Key) return Node;
		TArray<TSharedRef<IDetailTreeNode>> Children;
		Node->GetChildren(Children);
		if (auto Found = FindNode(Children, Key)) return Found;
	}
	return nullptr;
}

struct FDefaultRows
{
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
	TSharedPtr<IPropertyRowGenerator> Generator;
#endif
	TArray<TSharedRef<IDetailTreeNode>> Roots;

	explicit FDefaultRows(FClingActorScriptEditor& Ed)
	{
		auto Inspector = Ed.GetDefaultEditor();
		Ed.GetTabManager()->TryInvokeTab(FBlueprintEditorTabs::DefaultEditorID);
		Inspector->Tick(Inspector->GetCachedGeometry(), FSlateApplication::Get().GetCurrentTime(), 0.f);
		const auto View = Inspector->GetPropertyView();
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
		// IDetailsView did not expose its root nodes until 5.9. Use the
		// inspector's actual selection and the production row customization.
		if (View->GetSelectedObjects().Num() != 1) return;
		UObject* CDO = View->GetSelectedObjects()[0].Get();
		auto* BP = CDO ? Cast<UClingScriptBlueprint>(CDO->GetClass()->ClassGeneratedBy) : nullptr;
		if (!BP || !BP->ParentClass) return;
		// Match SKismetInspector. Without the editor's NotifyPostChange the
		// CDO changes but newly spawned actors still use the old defaults.
		FPropertyRowGeneratorArgs Args;
		Args.NotifyHook = &Ed;
		Generator = FModuleManager::GetModuleChecked<FPropertyEditorModule>("PropertyEditor")
			.CreatePropertyRowGenerator(Args);
		Generator->RegisterInstancedCustomPropertyLayout(BP->ParentClass,
			FOnGetDetailCustomizationInstance::CreateStatic(&SClingComponentPicker::MakeCustomization));
		Generator->SetObjects({CDO});
		Roots = Generator->GetRootTreeNodes();
#else
		Roots = View->GetRootTreeNodes();
#endif
	}

	TSharedPtr<SClingComponentPicker> Picker(FName Property = TEXT("HitZone")) const
	{
		const auto Node = FindNode(Roots, Property);
		return Node ? StaticCastSharedPtr<SClingComponentPicker>(
			FindWidget(Node->CreateNodeWidgets().ValueWidget, TEXT("SClingComponentPicker"))) : nullptr;
	}
};

TSharedPtr<SClingNativePropertyPanel> Panel(FAssetEditorToolkit& Ed)
{
	const auto Tab = Ed.GetTabManager()->TryInvokeTab(FName(TEXT("ClingScriptParentProperties")));
	return Tab ? StaticCastSharedPtr<SClingNativePropertyPanel>(
		FindWidget(Tab->GetContent(), TEXT("SClingNativePropertyPanel"))) : nullptr;
}

UClingScriptBlueprint* Make(UClass* Parent, const FString& Path, FName Key, int32 Radius)
{
	if (!Parent || FindPackage(nullptr, *Path) || FPackageName::DoesPackageExist(Path)) return nullptr;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = Parent;
	auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		CreatePackage(*Path), FName(*FPackageName::GetShortName(Path)), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
	if (!BP || !BP->SimpleConstructionScript) return nullptr;
	auto* SCS = BP->SimpleConstructionScript.Get();
	auto* Root = SCS->CreateNode(USphereComponent::StaticClass(), TEXT("Decoy"));
	auto* Actual = SCS->CreateNode(USphereComponent::StaticClass(), Key);
	if (!Root || !Actual) return nullptr;
	auto* Zone = CastChecked<USphereComponent>(Actual->ComponentTemplate);
	CastChecked<USphereComponent>(Root->ComponentTemplate)->InitSphereRadius(11);
	Zone->InitSphereRadius(float(Radius));
	Zone->ComponentTags.Add(TEXT("HitZone"));
	Zone->SetRelativeLocation(FVector(85, 0, 0));
	SCS->AddNode(Root);
	Root->AddChildNode(Actual);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
	return BP;
}

int32 Value(UClass* Class, FName Key)
{
	const FIntProperty* P = Class ? FindFProperty<FIntProperty>(Class, Key) : nullptr;
	return P ? P->GetPropertyValue_InContainer(Class->GetDefaultObject()) : MIN_int32;
}

FName Binding(UClass* Class)
{
	const auto* P = Class ? FindFProperty<FStructProperty>(Class, TEXT("HitZone")) : nullptr;
	if (!P || P->Struct != FComponentReference::StaticStruct()) return NAME_None;
	return P->ContainerPtrToValuePtr<FComponentReference>(Class->GetDefaultObject())->ComponentProperty;
}

int32 Invoke(AActor* Actor, FName Function)
{
	UFunction* Call = Actor ? Actor->FindFunction(Function) : nullptr;
	auto* Result = Call ? CastField<FIntProperty>(Call->GetReturnProperty()) : nullptr;
	if (!Result || Call->NumParms != 1) return -2;
	FStructOnScope Frame(Call);
	FEditorScriptExecutionGuard Guard;
	Actor->ProcessEvent(Call, Frame.GetStructMemory());
	return Result->GetPropertyValue_InContainer(Frame.GetStructMemory());
}

bool Verify(FAutomationTestBase& Test, UClingScriptBlueprint* BP, FName Key, int32 Radius, int32 Power, int32 Bonus)
{
	using namespace ClingFileScripts;
	UClass* Class = BP ? BP->GeneratedClass.Get() : nullptr;
	if (!Class || Class->GetSuperClass() != BP->ParentClass ||
		BP->ParentClass != FindLatestClass(GetStartupPackage().ToString() + TEXT(".ScriptPanelActor"))) return false;
	auto* World = GEditor->GetEditorWorldContext().World();
	auto* Spawn = World ? World->SpawnActor<AActor>(Class) : nullptr;
	if (!Spawn) return false;
	ON_SCOPE_EXIT { Spawn->Destroy(); };
	const int32 Result = Invoke(Spawn, TEXT("ReadHitZone"));
	const int32 Tagged = Invoke(Spawn, TEXT("ReadByTag"));
	const int32 Actual = Value(Class, TEXT("Power"));
	const int32 Extra = Value(Class, TEXT("Bonus"));
	Test.AddInfo(FString::Printf(TEXT("PROPERTY_ACTOR class=%s component=%s selected=%d tagged=%d power=%d bonus=%s"),
		*Class->GetPathName(), *Binding(Class).ToString(), Result, Tagged, Actual,
		Extra == MIN_int32 ? TEXT("absent") : *LexToString(Extra)));
	return Binding(Class) == Key && Result == Radius && Tagged == Radius && Actual == Power &&
		Extra == Bonus && Binding(BP->ParentClass).IsNone();
}

bool Save(FClingActorScriptEditor& Ed, UClingScriptBlueprint& BP)
{
	const auto Command = FInputBindingManager::Get().FindCommandInContext(TEXT("AssetEditor"), TEXT("SaveAsset"));
	TGuardValue<bool> ScriptedSave(GIsRunningUnattendedScript, true);
	return Command && Ed.GetToolkitCommands()->TryExecuteAction(Command.ToSharedRef()) &&
		!BP.GetOutermost()->IsDirty() && FPackageName::DoesPackageExist(BP.GetOutermost()->GetName());
}

bool CheckAddedSlot(FAutomationTestBase& Test, UClingScriptBlueprint& BP, FName Primary, bool bBoss, const TCHAR* Stage)
{
	auto* Field = FindFProperty<FStructProperty>(BP.GeneratedClass, TEXT("SecondaryZone"));
	if (!Field || Field->Struct != FComponentReference::StaticStruct()) return false;
	auto* World = GEditor->GetEditorWorldContext().World();
	auto* Spawn = World ? World->SpawnActor<AActor>(BP.GeneratedClass) : nullptr;
	if (!Spawn) return false;
	ON_SCOPE_EXIT { Spawn->Destroy(); };
	const auto* Ref = Field->ContainerPtrToValuePtr<FComponentReference>(Spawn);
	const auto* Sphere = Cast<USphereComponent>(Ref->GetComponent(Spawn));
	const int32 Size = Sphere ? FMath::RoundToInt(Sphere->GetUnscaledSphereRadius()) : -1;
	Test.AddInfo(FString::Printf(TEXT("PROPERTY_NEW_SLOT asset=%s key=%s radius=%d stage=%s"),
		*BP.GetName(), *Ref->ComponentProperty.ToString(), Size, Stage));
	return Ref->ComponentProperty == (bBoss ? Primary : FName(TEXT("Decoy"))) && Sphere &&
		Size == (bBoss ? 83 : 11) && Sphere->GetOwner() == Spawn && Binding(BP.GeneratedClass) == Primary;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativePropertyTest, "UECling.FileScripts.NativeProperties",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativePropertyTest::RunTest(const FString&)
{
	using namespace ClingPropertyTest;
	FString Root, Screens;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingPropertyRoot="), Root))
	{
		AddInfo(TEXT("Requires a disposable ScriptPanelActor fixture and -ClingPropertyRoot=/Game/ClingFields_<id>."));
		return true;
	}
	FParse::Value(FCommandLine::Get(), TEXT("ClingPropertyCapture="), Screens);
	if (!FApp::IsUnattended() || !Root.StartsWith(TEXT("/Game/ClingFields_")) || !FPackageName::IsValidLongPackageName(Root))
		return false;
	const bool bCreate = FParse::Param(FCommandLine::Get(), TEXT("ClingPropertyCreate"));
	const bool bLive = FParse::Param(FCommandLine::Get(), TEXT("ClingPropertyLive"));
	const bool bUpdated = FParse::Param(FCommandLine::Get(), TEXT("ClingPropertyUpdated"));
	const int32 Power = bUpdated ? 12 : (FParse::Param(FCommandLine::Get(), TEXT("ClingPropertyPower13")) ? 13 : 10);
	const bool bSlot = FParse::Param(FCommandLine::Get(), TEXT("ClingPropertyExtraSlot"));
	const FString Package = ClingFileScripts::GetStartupPackage().ToString();
	auto* Parent = ClingFileScripts::FindLatestClass(Package + TEXT(".ScriptPanelActor"));
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!Parent || !Editors || (bLive && bUpdated)) return false;
	auto* World = GEditor->GetEditorWorldContext().World();
	auto* Direct = World ? World->SpawnActor<AActor>(Parent) : nullptr;
	const int32 Empty = Invoke(Direct, TEXT("ReadHitZone"));
	const int32 NoTag = Invoke(Direct, TEXT("ReadByTag"));
	if (Direct) Direct->Destroy();
	AddInfo(FString::Printf(TEXT("PROPERTY_BASE reference=%d tag=%d"), Empty, NoTag));
	if (!TestTrue(TEXT("Base actor has no child components"), Direct && Empty == -1 && NoTag == -1)) return false;

	// A real header contains two classes with a property of the same name.
	// An edit through the non-Actor toolkit must affect exactly one of them.
	for (const bool bComponent : {false, true})
	{
		const FString Class = bComponent ? TEXT("ScriptPlainComponent") : TEXT("ScriptPlainSettings");
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = ClingFileScripts::FindLatestClass(Package + TEXT(".") + Class);
		if (!Factory->ParentClass) return false;
		const FString Path = Root / (TEXT("BP_Test") + Class);
		if (FindPackage(nullptr, *Path) || FPackageName::DoesPackageExist(Path)) return false;
		auto* Other = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			CreatePackage(*Path), FName(*FPackageName::GetShortName(Path)), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
		if (!Other || !Editors->OpenEditorForAsset(Other, EToolkitMode::Standalone, nullptr, false)) return false;
		ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(Other); };
		auto* Instance = Editors->FindEditorForAsset(Other, false);
		if (!Instance || Instance->GetEditorName() != TEXT("ClingTypedScriptEditor")) return false;
		auto* Editor = static_cast<FClingTypedScriptEditor*>(Instance);
		auto Fields = Panel(*Editor);
		if (!TestTrue(TEXT("Non-Actor parent field"), Fields && Fields->Doc.Fields.Num() == 1 &&
			Fields->InitialBox->GetText().ToString() == (bComponent ? TEXT("37") : TEXT("42")))) return false;
		auto& Source = Editor->GetSourcePane();
		const FString Header = Source.Sources[0].Text;
		Fields->InitialBox->SetText(FText::FromString(TEXT("68")));
		Fields->Apply();
		TestTrue(TEXT("Only the chosen declaration was changed"), Source.Sources[0].Text ==
			Header.Replace(bComponent ? TEXT("Amount = 37;") : TEXT("Amount = 42;"), TEXT("Amount = 68;")));
		Fields->Undo();
		TestFalse(TEXT("No project changes"), Source.HasSourceEdits());
		Source.Sources[0].Text = Header;
		AddInfo(TEXT("PROPERTY_PLAIN round_trip=") + Class);
	}

	TArray<TWeakObjectPtr<UClingScriptBlueprint>> Assets;
	bool bClose = true;
	auto Close = [Editors](const TArray<TWeakObjectPtr<UClingScriptBlueprint>>& Children)
	{
		for (auto BP : Children)
			if (BP.IsValid()) Editors->CloseAllEditorsForAsset(BP.Get());
	};
	ON_SCOPE_EXIT { if (bClose) Close(Assets); };
	FClingActorScriptEditor* First = nullptr;
	for (int32 I = 0; I < 2; ++I)
	{
		FString Path = Root / (I ? TEXT("BP_Boss") : TEXT("BP_Scout"));
		const FName Key = I ? FName(TEXT("BossZone")) : FName(TEXT("ScoutZone"));
		const int32 Radius = I ? 83 : 37;
		auto* BP = bCreate ? Make(Parent, Path, Key, Radius) :
			LoadObject<UClingScriptBlueprint>(nullptr, *(Path + TEXT(".") + FPackageName::GetShortName(Path)));
		if (!TestTrue(TEXT("Open script Actor"), BP && BP->ParentClass == Parent && FClingActorScriptEditor::Supports(*BP) &&
			Editors->OpenEditorForAsset(BP, EToolkitMode::Standalone, nullptr, false))) return false;
		Assets.Add(BP);
		auto* Instance = Editors->FindEditorForAsset(BP, false);
		if (!Instance || Instance->GetEditorName() != TEXT("ClingActorScriptEditor")) return false;
		auto* Ed = static_cast<FClingActorScriptEditor*>(Instance);
		if (!I) First = Ed;
		if (bCreate) Ed->Compile();
		const FDefaultRows Rows(*Ed);
		auto Pick = Rows.Picker();
		if (!TestTrue(TEXT("Native Asset Defaults picker contains both SCS variables"), Pick && Pick->Owner() == BP &&
			Pick->Choices().Contains(TEXT("Decoy")) && Pick->Choices().Contains(Key))) return false;
		if (bCreate)
		{
			auto* Unassigned = World->SpawnActor<AActor>(BP->GeneratedClass);
			if (!Unassigned) return false;
			const bool bEmptySafe = Unassigned->GetRootComponent() &&
				FComponentReference().GetComponent(Unassigned) == Unassigned->GetRootComponent() &&
				Invoke(Unassigned, TEXT("ReadHitZone")) == -1 && Invoke(Unassigned, TEXT("ReadByTag")) == Radius;
			Unassigned->Destroy();
			if (!TestTrue(TEXT("Guard against the implicit root when no component is chosen"), bEmptySafe)) return false;
			AddInfo(FString::Printf(TEXT("PROPERTY_EMPTY asset=%s ue_fallback=root script=-1 tag=%d"), *BP->GetName(), Radius));
			Pick->Select(TEXT("NoSuchField"));
			TestTrue(TEXT("Unknown component refused"), Binding(BP->GeneratedClass).IsNone());
			Pick->Select(Key);
			if (!TestTrue(TEXT("Writes only the selected child"), Binding(BP->GeneratedClass) == Key &&
				Binding(Parent).IsNone() && Ed->GetSourcePane().HasSourceEdits() == false)) return false;
			if (!TestTrue(TEXT("Picker assignment is undoable and redoable"),
				Ed->GetToolkitCommands()->TryExecuteAction(FGenericCommands::Get().Undo.ToSharedRef()) &&
				Binding(BP->GeneratedClass).IsNone() &&
				Ed->GetToolkitCommands()->TryExecuteAction(FGenericCommands::Get().Redo.ToSharedRef()) &&
				Binding(BP->GeneratedClass) == Key)) return false;
			if (I)
			{
				auto* PowerField = FindFProperty<FIntProperty>(Parent, TEXT("Power"));
				if (!PowerField) return false;
				PowerField->SetPropertyValue_InContainer(BP->GeneratedClass->GetDefaultObject(), 75);
				FBlueprintEditorUtils::MarkBlueprintAsModified(BP);
			}
			if (!TestTrue(TEXT("Save this configuration"), Save(*Ed, *BP))) return false;
		}
		if (!TestTrue(TEXT("Script reads the correct component by reference AND tag"),
			Verify(*this, BP, Key, Radius, I ? 75 : Power, bUpdated ? 7 : MIN_int32))) return false;
		if (bUpdated && bSlot && !TestTrue(TEXT("Panel-created binding survives reopening"),
			CheckAddedSlot(*this, *BP, Key, I != 0, TEXT("reopen")))) return false;
	}

	// Both tabs must edit the same unsaved buffer, with the folded preamble intact.
	Editors->OpenEditorForAsset(Assets[0].Get(), EToolkitMode::Standalone, nullptr, true);
	auto PanelView = Panel(*First);
	auto& Pane = First->GetSourcePane();
	if (!TestTrue(TEXT("C++ Fields tab"), PanelView && PanelView->Refresh(true) && Pane.SourceEditor &&
		Pane.Sources[0].RelativePath == TEXT("Scripts/ScriptPanelActor.h") && PanelView->Doc.Fields.Num() >= 2 &&
		PanelView->Doc.Fields[0].Value.Name == TEXT("Power") && !Pane.HasSourceEdits())) return false;
	const FString Original = Pane.Sources[0].Text;
	const auto SetPower = [&Pane, Original, Power](int32 Next)
	{
		const FString Initial = FString::Printf(TEXT("int32 Power = %d;"), Power);
		const FString Changed = Original.Replace(*Initial, *FString::Printf(TEXT("int32 Power = %d;"), Next));
		Pane.SourceEditor->SetText(FText::FromString(Changed.Mid(Pane.HiddenPrefix.Len())));
	};
	PanelView->Select(0);
	PanelView->Jump();
	// Ensure a failed assertion in this draft-only block never saves it.
	bool bDiscard = true;
	ON_SCOPE_EXIT
	{
		if (bDiscard && Pane.HasSourceEdits()) { Pane.Sources[0].Text = Original; Pane.SelectSource(0); }
	};
	SetPower(47);
	if (!TestTrue(TEXT("C++ draft reflected immediately"), PanelView->Refresh() &&
		PanelView->InitialBox->GetText().ToString() == TEXT("47") && Pane.HasSourceEdits())) return false;
	PanelView->InitialBox->SetText(FText::FromString(TEXT("99")));
	SetPower(48);
	PanelView->Apply();
	TestTrue(TEXT("Stale form refuses to overwrite C++"), PanelView->bOutOfDate && Pane.Sources[0].Text.Contains(TEXT("Power = 48;")));
	SetPower(Power);
	PanelView->Refresh(true);
	PanelView->Select(INDEX_NONE);
	PanelView->NameBox->SetText(FText::FromString(TEXT("Decoy")));
	PanelView->Apply();
	TestTrue(TEXT("Cannot shadow an SCS variable"), PanelView->bError && !Pane.HasSourceEdits());
	PanelView->NameBox->SetText(FText::FromString(TEXT("BossZone")));
	PanelView->Apply();
	TestTrue(TEXT("Cannot shadow a sibling asset's component"), PanelView->bError &&
		PanelView->Message.Contains(TEXT("BP_Boss")) && !Pane.HasSourceEdits());
	PanelView->NameBox->SetText(FText::FromString(TEXT("TargetSlot")));
	PanelView->Choose(SClingNativePropertyPanel::EChoice::Type, TEXT("FComponentReference"));
	PanelView->Apply();
	TestTrue(TEXT("Insert an ordinary FComponentReference into the correct file"), Pane.Sources[0].Text.Contains(TEXT("FComponentReference TargetSlot;")) &&
		Pane.SourceEditor->GetText().ToString().Contains(TEXT("FComponentReference TargetSlot;")) && PanelView->CanUndo());
	PanelView->Undo();
	if (!TestTrue(TEXT("Undo returns to an unchanged header"), Pane.Sources[0].Text == Original && !Pane.HasSourceEdits())) return false;
	AddInfo(TEXT("PROPERTY_DRAFT code=47 stale=48 duplicate=blocked add=TargetSlot undo=exact"));
	PanelView->Select(0);
	PanelView->Jump();
	if (!Screens.IsEmpty())
	{
		auto Window = FSlateApplication::Get().FindWidgetWindow(PanelView.ToSharedRef());
		TestTrue(TEXT("Capture header panel"), Window && ClingViewTest::Capture(Window->GetContent(), Screens, TEXT("fields.png")));
		First->GetTabManager()->TryInvokeTab(FBlueprintEditorTabs::ConstructionScriptEditorID);
		First->GetTabManager()->TryInvokeTab(FBlueprintEditorTabs::DefaultEditorID);
		const int32 Implementation = Pane.FindSource(TEXT("Scripts/ScriptPanelActor.cpp"));
		if (Implementation != INDEX_NONE) Pane.SelectSource(Implementation);
		TestTrue(TEXT("Capture binding"), Window && ClingViewTest::Capture(Window->GetContent(), Screens, TEXT("bindings.png")));
		Pane.SelectSource(0);
		auto* Boss = static_cast<FClingActorScriptEditor*>(Editors->FindEditorForAsset(Assets[1].Get(), true));
		if (auto Other = Boss ? Panel(*Boss) : nullptr)
		{
			Other->Select(0);
			Other->Jump();
			const FDefaultRows Rows(*Boss);
			const auto Chosen = Rows.Picker();
			auto OtherWindow = FSlateApplication::Get().FindWidgetWindow(Other.ToSharedRef());
			TestTrue(TEXT("Inherited C++ and overridden asset defaults visible together"), Chosen && OtherWindow &&
				ClingViewTest::Capture(OtherWindow->GetContent(), Screens, TEXT("fields-boss.png")));
		}
		else AddError(TEXT("Could not display the second child."));
	}
	// Compare an otherwise identical default edit with forced reinstancing.
	// Also keep an overridden live instance independent of its Blueprint CDO.
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingPropertyDefault")))
	{
		const auto Before = ClingFileScripts::GetStatus();
		if (bUpdated || bLive || !World || Before.ActiveGeneration.IsEmpty() || Before.Phase != TEXT("active")) return false;
		auto* Scout = World->SpawnActor<AActor>(Assets[0]->GeneratedClass);
		auto* Custom = World->SpawnActor<AActor>(Assets[0]->GeneratedClass);
		auto* Boss = World->SpawnActor<AActor>(Assets[1]->GeneratedClass);
		const auto* Field = FindFProperty<FIntProperty>(Parent, TEXT("Power"));
		if (!Scout || !Custom || !Boss || !Field) return false;
		Field->SetPropertyValue_InContainer(Custom, 91);
		const bool bControl = FParse::Param(FCommandLine::Get(), TEXT("UEClingReinstanceDefaults"));
		const int32 Next = Power == 10 ? 13 : 10;
		const auto Compiles = MakeShared<int32>(0);
		const auto Listener = GEditor->OnBlueprintPreCompile().AddLambda([Assets, Compiles](UBlueprint* BP)
		{
			if (BP && (BP == Assets[0].Get() || BP == Assets[1].Get())) ++*Compiles;
		});
		SetPower(Next);
		const double Start = FPlatformTime::Seconds();
		if (!Pane.SaveEditedAsset())
		{
			GEditor->OnBlueprintPreCompile().Remove(Listener);
			Scout->Destroy();
			Custom->Destroy();
			Boss->Destroy();
			return false;
		}
		bDiscard = bClose = false;
		AddCommand(new FFunctionLatentCommand([this, Before, Next, Assets, Listener, Compiles, Close, Start, bControl,
			OldClass = TWeakObjectPtr<UClass>(Parent), FirstClass = TWeakObjectPtr<UClass>(Scout->GetClass()),
			SecondClass = TWeakObjectPtr<UClass>(Boss->GetClass()), OldScout = TWeakObjectPtr<AActor>(Scout),
			OldCustom = TWeakObjectPtr<AActor>(Custom), OldBoss = TWeakObjectPtr<AActor>(Boss)]()
		{
			const auto State = ClingFileScripts::GetStatus();
			const double Elapsed = FPlatformTime::Seconds() - Start;
			const bool bActive = State.Phase == TEXT("active") && !State.ActiveGeneration.IsEmpty() &&
				State.ActiveGeneration != Before.ActiveGeneration;
			if (!bActive && Elapsed < 120 && !State.Phase.EndsWith(TEXT("failed")) &&
				!State.Phase.EndsWith(TEXT("required"))) return false;
			GEditor->OnBlueprintPreCompile().Remove(Listener);
			ON_SCOPE_EXIT
			{
				if (OldScout.IsValid()) OldScout->Destroy();
				if (OldCustom.IsValid()) OldCustom->Destroy();
				if (OldBoss.IsValid()) OldBoss->Destroy();
				Close(Assets);
			};
			if (!TestTrue(TEXT("Applied the changed literal"), bActive && Assets[0].IsValid() && Assets[1].IsValid())) return true;
			auto* Current = Assets[0]->ParentClass.Get();
			const bool bSame = OldClass.IsValid() && Current == OldClass.Get() && FirstClass.IsValid() && SecondClass.IsValid() &&
				FirstClass.Get() == Assets[0]->GeneratedClass && SecondClass.Get() == Assets[1]->GeneratedClass;
			const auto Read = [](AActor* Actor)
			{
				const auto* Property = Actor ? FindFProperty<FIntProperty>(Actor->GetClass(), TEXT("Power")) : nullptr;
				return Property ? Property->GetPropertyValue_InContainer(Actor) : MIN_int32;
			};
			const int32 Inherited = Read(OldScout.Get()), CustomValue = Read(OldCustom.Get()), Overridden = Read(OldBoss.Get());
			auto* EditorWorld = GEditor->GetEditorWorldContext().World();
			auto* Fresh = EditorWorld ? EditorWorld->SpawnActor<AActor>(Assets[0]->GeneratedClass) : nullptr;
			auto* FreshParent = EditorWorld && Current ? EditorWorld->SpawnActor<AActor>(Current) : nullptr;
			auto* FreshBoss = EditorWorld ? EditorWorld->SpawnActor<AActor>(Assets[1]->GeneratedClass) : nullptr;
			AddInfo(FString::Printf(TEXT("PROPERTY_DEFAULT expected=%d same_class=%d precompiles=%d old=%d custom=%d boss=%d fresh=%d base=%d new_boss=%d seconds=%.6f"),
				Next, bSame, *Compiles, Inherited, CustomValue, Overridden, Read(Fresh), Read(FreshParent), Read(FreshBoss), Elapsed));
			TestTrue(TEXT("New objects and child defaults use the right constructors and overrides"),
				Current && Value(Current, TEXT("Power")) == Next && Value(Assets[0]->GeneratedClass, TEXT("Power")) == Next &&
				Value(Assets[1]->GeneratedClass, TEXT("Power")) == 75 && Read(Fresh) == Next && Read(FreshParent) == Next &&
				Read(FreshBoss) == 75 && Invoke(Fresh, TEXT("ReadHitZone")) == 37 && Invoke(FreshBoss, TEXT("ReadHitZone")) == 83);
			if (Fresh) Fresh->Destroy();
			if (FreshParent) FreshParent->Destroy();
			if (FreshBoss) FreshBoss->Destroy();
			if (!bControl)
			{
				TestTrue(TEXT("Default-only edits avoid Blueprint compilation and preserve the same live objects"),
					bSame && !*Compiles && Inherited == Next && CustomValue == 91 && Overridden == 75 &&
					Invoke(OldScout.Get(), TEXT("ReadHitZone")) == 37 && Invoke(OldBoss.Get(), TEXT("ReadHitZone")) == 83);
			}
			return true;
		}));
		return true;
	}
	// An invalid reflected member must be rejected before it changes the
	// class of a live object. Restore only the exact draft written below.
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingPropertyReject")))
	{
		const auto Initial = ClingFileScripts::GetStatus();
		if (!bUpdated || bLive || bCreate || !Original.Contains(TEXT("int32 Bonus = 7;")) ||
			Initial.Phase != TEXT("active") || Initial.ActiveGeneration.IsEmpty() || !World) return false;
		auto* Existing = World->SpawnActor<AActor>(Assets[0]->GeneratedClass);
		if (!Existing || Invoke(Existing, TEXT("ReadHitZone")) != 37) return false;
		const FString Bad = Original.Replace(TEXT("int32 Bonus = 7;"), TEXT("FUnknownClingPropertyType Bonus;"));
		const auto SetDraft = [Weak = Pane.AsWeak()](const FString& Expected, const FString& Text)
		{
			const auto P = Weak.Pin();
			if (!P || P->SelectedSource != 0 || P->Sources.IsEmpty() || P->Sources[0].Text != Expected ||
				P->HasSourceEdits() || !P->SourceEditor) return false;
			P->SourceEditor->SetText(FText::FromString(Text.Mid(P->HiddenPrefix.Len())));
			if (P->Sources[0].Text == Text && P->SaveSourceEdits()) return true;
			P->Sources[0].Text = Expected;
			P->SelectSource(0);
			return false;
		};
		if (!TestTrue(TEXT("Save invalid reflected type in disposable fixture"), SetDraft(Original, Bad)))
		{
			Existing->Destroy();
			return false;
		}
		bDiscard = bClose = false;
		AddCommand(new FFunctionLatentCommand([this, Close, Assets, Initial, SetDraft, Bad, Original, PanelView,
			Actor = TWeakObjectPtr<AActor>(Existing), bRestoring = false, Deadline = FPlatformTime::Seconds() + 90.]() mutable
		{
			const auto State = ClingFileScripts::GetStatus();
			const bool bReady = bRestoring ? State.Phase == TEXT("active") : State.Phase == TEXT("build_failed");
			if (!bReady && FPlatformTime::Seconds() < Deadline && !State.Phase.EndsWith(TEXT("required"))) return false;
			const bool bUsable = Actor.IsValid() && Assets[0].IsValid() && Actor->GetClass() == Assets[0]->GeneratedClass &&
				Invoke(Actor.Get(), TEXT("ReadHitZone")) == 37 && Value(Actor->GetClass(), TEXT("Bonus")) == 7;
			AddInfo(FString::Printf(TEXT("PROPERTY_RECOVERY step=%s phase=%s same_generation=%d old_instance=%d detail=%s"),
				bRestoring ? TEXT("restored") : TEXT("invalid"), *State.Phase,
				Initial.ActiveGeneration == State.ActiveGeneration, bUsable, *State.Message));
			if (!bRestoring)
			{
				TestTrue(TEXT("Rejected UHT input preserves old generation and instance"), bReady && bUsable &&
					State.ActiveGeneration == Initial.ActiveGeneration && PanelView->Refresh() && PanelView->Doc.Source == Bad);
				if (TestTrue(TEXT("Correct the invalid header using the same code editor"), SetDraft(Bad, Original)))
				{
					bRestoring = true;
					Deadline = FPlatformTime::Seconds() + 90.;
					return false;
				}
			}
			else TestTrue(TEXT("Corrected code is active without recreating the object"),
				bReady && bUsable && PanelView->Refresh() && PanelView->Doc.Source == Original);
			if (Actor.IsValid()) Actor->Destroy();
			Close(Assets);
			return true;
		}));
		return true;
	}
	if (!bLive) return true;

	const auto Prior = ClingFileScripts::GetStatus();
	if (!TestTrue(TEXT("Clean fixture for a single native layout change"), !Prior.ActiveGeneration.IsEmpty() &&
		Original.Contains(TEXT("int32 Power = 10;")) && !Original.Contains(TEXT("int32 Bonus")) &&
		!Assets[0]->GetOutermost()->IsDirty() && !Assets[1]->GetOutermost()->IsDirty())) return false;
	const bool bResave = FParse::Param(FCommandLine::Get(), TEXT("ClingPropertyExternalResave"));
	PanelView->InitialBox->SetText(FText::FromString(bResave ? TEXT("11") : TEXT("12")));
	PanelView->Apply();
	PanelView->Select(INDEX_NONE);
	PanelView->NameBox->SetText(FText::FromString(TEXT("Bonus")));
	PanelView->CategoryBox->SetText(FText::FromString(TEXT("Combat")));
	PanelView->InitialBox->SetText(FText::FromString(TEXT("7")));
	PanelView->Apply();
	if (!TestTrue(TEXT("Two changes in one unsaved header"), Pane.Sources[0].Text.Contains(TEXT("int32 Bonus = 7;")) &&
		Pane.Sources[0].Text.Contains(bResave ? TEXT("int32 Power = 11;") : TEXT("int32 Power = 12;")) &&
		!Parent->FindPropertyByName(TEXT("Bonus")))) return false;
	if (bSlot)
	{
		PanelView->Select(INDEX_NONE);
		PanelView->NameBox->SetText(FText::FromString(TEXT("SecondaryZone")));
		PanelView->Choose(SClingNativePropertyPanel::EChoice::Type, TEXT("FComponentReference"));
		PanelView->Apply();
		if (!TestTrue(TEXT("Add a component reference from the form"), Pane.Sources[0].Text.Contains(
			TEXT("FComponentReference SecondaryZone;")) && !Parent->FindPropertyByName(TEXT("SecondaryZone")))) return false;
	}
	const double Start = FPlatformTime::Seconds();
	if (!TestTrue(TEXT("Save and build via the shared editor"), Pane.SaveEditedAsset())) return false;
	FString Superseded;
	if (bResave)
	{
		// No second RequestBuild. Only the directory watcher can submit the new
		// bytes. Both writes occur before the next game-thread tick.
		const auto Submitted = ClingFileScripts::GetStatus();
		const auto& Source = Pane.Sources[0];
		const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), Source.RelativePath);
		TArray<uint8> Contents;
		if (!TestTrue(TEXT("Warm build started before the external edit"),
			Submitted.Phase == TEXT("building") && !Submitted.JobId.IsEmpty() && Submitted.JobId != Prior.JobId &&
			FPaths::GetCleanFilename(File) == TEXT("ScriptPanelActor.h") &&
			FFileHelper::LoadFileToArray(Contents, *File) && Contents == Source.SavedBytes)) return false;
		constexpr ANSICHAR Match[] = "int32 Power = 11;";
		int32 Offset = INDEX_NONE;
		for (int32 I = 0; I + int32(sizeof(Match)) - 1 <= Contents.Num(); ++I)
		{
			if (FMemory::Memcmp(Contents.GetData() + I, Match, sizeof(Match) - 1) == 0)
			{
				if (Offset != INDEX_NONE) return false;
				Offset = I + int32(sizeof(Match)) - 3;
			}
		}
		if (Offset == INDEX_NONE) return false;
		Contents[Offset] = '2';
		if (!TestTrue(TEXT("External editor superseded the draft"), FFileHelper::SaveArrayToFile(Contents, *File))) return false;
		Superseded = Submitted.JobId;
	}
	bDiscard = bClose = false;
	AddCommand(new FFunctionLatentCommand([this, Assets, Editors, Close, Prior, Start, bSlot, Superseded, Frames = 0]() mutable
	{
		const auto State = ClingFileScripts::GetStatus();
		const double Seconds = FPlatformTime::Seconds() - Start;
		const bool bApplied = State.Phase == TEXT("active") && !State.ActiveGeneration.IsEmpty() &&
			State.ActiveGeneration != Prior.ActiveGeneration;
		if (!bApplied && Seconds < 180 && !State.Phase.EndsWith(TEXT("failed")) &&
			!State.Phase.EndsWith(TEXT("required"))) return false;
		// Keep the settling period for the two inspectors separate from the
		// first observation of the active generation.
		if (bApplied && !Frames)
		{
			AddInfo(FString::Printf(TEXT("PROPERTY_FIRST_ACTIVE time_s=%.6f job=%s generation=%s"),
				Seconds, *State.JobId, *State.ActiveGeneration));
		}
		if (bApplied && ++Frames < 6) return false;
		ON_SCOPE_EXIT { Close(Assets); };
		AddInfo(FString::Printf(TEXT("PROPERTY_LIVE phase=%s time_s=%.3f before=%s after=%s message=%s"),
			*State.Phase, Seconds, *Prior.ActiveGeneration, *State.ActiveGeneration, *State.Message));
		if (!TestTrue(TEXT("New generation is active in the same process"), bApplied)) return true;
		if (!Superseded.IsEmpty())
		{
			AddInfo(FString::Printf(TEXT("PROPERTY_RESAVE discarded=%s active=%s"), *Superseded, *State.JobId));
			TestTrue(TEXT("Watcher submitted distinct contents in a second job"), State.JobId != Superseded);
		}
		for (int32 I = 0; I < Assets.Num(); ++I)
		{
			auto* BP = Assets[I].Get();
			auto* Instance = BP ? Editors->FindEditorForAsset(BP, false) : nullptr;
			if (!TestTrue(TEXT("Configuration editor remains open"), Instance && Instance->GetEditorName() == TEXT("ClingActorScriptEditor"))) continue;
			auto* Ed = static_cast<FClingActorScriptEditor*>(Instance);
			const auto View = Panel(*Ed);
			TestTrue(TEXT("Both editors show the new field"), View && View->Refresh() && View->Doc.Fields.Num() == (bSlot ? 4 : 3) &&
				View->Doc.Fields[2].Value.Name == TEXT("Bonus") && !Ed->GetSourcePane().HasSourceEdits());
			const FDefaultRows Rows(*Ed);
			const auto Pick = Rows.Picker();
			const FName Key = I ? FName(TEXT("BossZone")) : FName(TEXT("ScoutZone"));
			const auto Details = Ed->GetDefaultEditor()->GetPropertyView();
			const bool bCorrectCDO = Details->GetSelectedObjects().Contains(BP->GeneratedClass->GetDefaultObject());
			const bool bBonus = FindNode(Rows.Roots, TEXT("Bonus")).IsValid();
			AddInfo(FString::Printf(TEXT("PROPERTY_INSPECTOR asset=%s picker=%d current=%s selected_cdo=%d has_bonus=%d"),
				*BP->GetName(), Pick.IsValid(), Pick ? *Pick->Current().ToString() : TEXT("-"), bCorrectCDO, bBonus));
			TestTrue(TEXT("Defaults view rebound to new CDO"), bCorrectCDO && bBonus && Pick &&
				Pick->Owner() == BP && Pick->Current().ToString() == Key.ToString());
			TestTrue(TEXT("Reinstanced children retain their own SCS choice and overrides"),
				Verify(*this, BP, Key, I ? 83 : 37, I ? 75 : 12, 7));
			if (bSlot)
			{
				const auto Added = Rows.Picker(TEXT("SecondaryZone"));
				auto* Field = FindFProperty<FStructProperty>(BP->GeneratedClass, TEXT("SecondaryZone"));
				if (!TestTrue(TEXT("New slot available without reopening"), Added && Added->Owner() == BP &&
					Field && Field->Struct == FComponentReference::StaticStruct())) continue;
				const FName Choice = I ? Key : FName(TEXT("Decoy"));
				Added->Select(Choice);
				if (!TestTrue(TEXT("New slot resolves its own instance only"),
					CheckAddedSlot(*this, *BP, Key, I != 0, TEXT("live")))) continue;
				if (!TestTrue(TEXT("Undo newly bound slot"), Ed->GetToolkitCommands()->TryExecuteAction(FGenericCommands::Get().Undo.ToSharedRef()) &&
					Field->ContainerPtrToValuePtr<FComponentReference>(BP->GeneratedClass->GetDefaultObject())->ComponentProperty.IsNone())) continue;
				if (!TestTrue(TEXT("Redo newly bound slot"), Ed->GetToolkitCommands()->TryExecuteAction(FGenericCommands::Get().Redo.ToSharedRef()) &&
					CheckAddedSlot(*this, *BP, Key, I != 0, TEXT("redo")))) continue;
				TestTrue(TEXT("Save binding after the parent layout changed"), Save(*Ed, *BP));
			}
		}
		return true;
	}));
	return true;
}
#endif
