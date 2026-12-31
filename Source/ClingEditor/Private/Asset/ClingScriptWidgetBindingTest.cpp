// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingViewTestUtils.h"
#include "Framework/Docking/TabManager.h"
#include "Misc/ScopeExit.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "WidgetBlueprintEditor.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/Input/SButton.h"
#include "ClingScriptBlueprint.h"
#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetBlueprintGeneratedClass.h"
#include "Blueprint/WidgetTree.h"
#include "Components/NativeWidgetHost.h"
#include "EdGraphSchema_K2.h"
#include "Editor.h"
#include "Engine/World.h"
#include "Tests/AutomationEditorCommon.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_VariableGet.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "WidgetBlueprint.h"
#include "Widgets/Text/STextBlock.h"

namespace ClingWidgetBindingTest
{
static FString ScreenPath(const FString& Folder)
{
	const FString Name = FParse::Param(FCommandLine::Get(), TEXT("ClingUMGFunction")) ?
		TEXT("WBP_ScoreFormula") : TEXT("WBP_ScoreBoard");
	return Folder / (Name + TEXT(".") + Name);
}

static bool Save(UBlueprint& Asset, bool bSaveBinding = false)
{
	FSavePackageArgs Args;
	Args.TopLevelFlags = RF_Public | RF_Standalone;
	const FString File = FPackageName::LongPackageNameToFilename(Asset.GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension());
	return (bSaveBinding || !FPaths::FileExists(File)) && UPackage::SavePackage(Asset.GetOutermost(), &Asset, *File, Args);
}

static UClingScriptBlueprint* MakeControl(FAutomationTestBase& Test, UPackage* Outer, FName Name, bool bExtra = false)
{
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = UNativeWidgetHost::StaticClass();
	auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		Outer, Name, RF_Transactional | (Outer == GetTransientPackage() ? RF_Transient : RF_Public | RF_Standalone), nullptr, GWarn));
	if (!BP) return nullptr;

	FString Source = TEXT("#include \"Styling/CoreStyle.h\"\n#include \"Widgets/Text/STextBlock.h\"\n") + FClingScriptDocument::EmptyClass(*BP);
	Source.ReplaceInline(TEXT("};"), TEXT(
		"    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=\"Data\")\n"
		"    int32 Score = 7;\n\n"
		"    UPROPERTY()\n"
		"    FGetInt32 ScoreDelegate;\n\n"
		"    TSharedRef<SWidget> RebuildWidget() override\n"
		"    {\n"
		"        SetContent(SNew(STextBlock)\n"
		"        .Font(FCoreStyle::GetDefaultFontStyle(\"Bold\", 64))\n"
		"        .Justification(ETextJustify::Center)\n"
		"        .ColorAndOpacity(FLinearColor(0.36f, 0.91f, 1.f))\n"
		"        .Text_Lambda([Weak = MakeWeakObjectPtr(this)]()\n"
		"        {\n"
		"            auto* Host = Weak.Get();\n"
		"            if (!Host) return FText::GetEmpty();\n"
		"            int32 Value = Host->CanSafelyRouteEvent() && Host->ScoreDelegate.IsBound()\n"
		"                ? Host->ScoreDelegate.Execute() : Host->Score;\n"
		"            return FText::FromString(FString::FromInt(Value));\n"
		"        }));\n"
		"        return Super::RebuildWidget();\n"
		"    }\n"
		"};\n"));
	if (bExtra)
	{
		Source.ReplaceInline(TEXT("    TSharedRef<SWidget> RebuildWidget"), TEXT(
			"    UPROPERTY(EditAnywhere) FText Caption;\n"
			"    UPROPERTY() FGetText CaptionDelegate;\n"
			"    UPROPERTY(EditAnywhere) float Fill;\n"
			"    UPROPERTY() UWidget::FGetFloat FillDelegate;\n"
			"    UPROPERTY(EditAnywhere) bool bHighlight;\n"
			"    UPROPERTY() FGetBool bHighlightDelegate;\n"
			"    UPROPERTY(EditAnywhere) FLinearColor Tint;\n"
			"    UPROPERTY() FGetLinearColor TintDelegate;\n"
			"    UFUNCTION(BlueprintCallable)\n"
			"    int32 ReadFlags()\n"
			"    {\n"
			"        int32 Result = 0;\n"
			"        if (CaptionDelegate.IsBound() && CaptionDelegate.Execute().ToString() == TEXT(\"Slate\")) Result |= 1;\n"
			"        if (FillDelegate.IsBound() && FillDelegate.Execute() == 0.25f) Result |= 2;\n"
			"        if (bHighlightDelegate.IsBound() && bHighlightDelegate.Execute()) Result |= 4;\n"
			"        if (TintDelegate.IsBound() && TintDelegate.Execute().G == 0.75f) Result |= 8;\n"
			"        return Result;\n"
			"    }\n"
			"    TSharedRef<SWidget> RebuildWidget"));
	}
	Test.AddInfo(TEXT("Script control source\n") + Source);
	FClingScriptDocument Rejected;
	FString Why;
	for (const TCHAR* Invalid : {TEXT("UPROPERTY(BlueprintAssignable)\n    FGetInt32"), TEXT("UPROPERTY()\n    UWidget::FGenerateWidgetForObject"),
		TEXT("UPROPERTY()\n    UWrongScope::FGetInt32")})
	{
		const FString Bad = Source.Replace(TEXT("UPROPERTY()\n    FGetInt32"), Invalid);
		if (!Test.TestFalse(TEXT("Reject multicast flags, parameters and unrelated scopes"),
			FClingScriptDocument::Parse(*BP, Bad, Rejected, Why))) return nullptr;
	}
	FClingScriptDocument::SetDraft(*BP, Source);
	FString Error;
	if (FClingScriptDocument::Compile(*BP, Error)) return BP;
	Test.AddError(Error);
	return nullptr;
}

static bool CheckPair(FAutomationTestBase& Test, UClass* Class)
{
	const auto* Value = FindFProperty<FIntProperty>(Class, TEXT("Score"));
	const auto* Getter = FindFProperty<FDelegateProperty>(Class, TEXT("ScoreDelegate"));
	if (!Test.TestTrue(TEXT("UMG property is editable"), Value && Value->HasAnyPropertyFlags(CPF_Edit)) ||
		!Test.TestTrue(TEXT("Single-cast, native signature"), Getter && Getter->SignatureFunction &&
			Getter->SignatureFunction->GetOuter() == UWidget::StaticClass() &&
			Getter->SignatureFunction->GetName() == TEXT("GetInt32__DelegateSignature"))) return false;
	const auto* Return = Getter->SignatureFunction->GetReturnProperty();
	Test.AddInfo(FString::Printf(TEXT("UMG target %s Score @%d ScoreDelegate @%d signature=%s"), *Class->GetPathName(),
		Value->GetOffset_ForInternal(), Getter->GetOffset_ForInternal(), *Getter->SignatureFunction->GetPathName()));
	return Test.TestTrue(TEXT("Designer getter returns the editable type"), Return && Value->SameType(Return));
}

static bool CheckFallback(FAutomationTestBase& Test, UClass* Class)
{
	TStrongObjectPtr<UNativeWidgetHost> Control(NewObject<UNativeWidgetHost>(GetTransientPackage(), Class));
	const TSharedRef<SWidget> Box = Control->TakeWidget();
	Box->SlatePrepass(1.f);
	auto Content = Control->GetContent();
	if (!Test.TestTrue(TEXT("Unbound scripted label"), Content && Content->GetType() == TEXT("STextBlock"))) return false;
	auto Text = StaticCastSharedPtr<STextBlock>(Content);
	Text->UpdateAllAttributes();
	Test.AddInfo(TEXT("Unbound label default=") + Text->GetText().ToString());
	return Test.TestEqual(TEXT("Falls back to editable Score without binding"), Text->GetText().ToString(), FString(TEXT("7")));
}

static UWidgetBlueprint* MakeScreen(FAutomationTestBase& Test, UPackage* Outer, FName Name, UClass* Control,
	bool bExtra = false)
{
	auto* Screen = Cast<UWidgetBlueprint>(FKismetEditorUtilities::CreateBlueprint(UUserWidget::StaticClass(),
		Outer, Name, BPTYPE_Normal, UWidgetBlueprint::StaticClass(), UWidgetBlueprintGeneratedClass::StaticClass()));
	if (!Screen || !Screen->WidgetTree) return nullptr;
	auto* Label = Screen->WidgetTree->ConstructWidget<UNativeWidgetHost>(Control, TEXT("ScoreLabel"));
	if (!Label) return nullptr;
	Label->bIsVariable = true;
	Screen->WidgetTree->RootWidget = Label;
	TArray<FString> Names = {TEXT("Score")};
	if (bExtra) Names.Append({TEXT("Caption"), TEXT("Fill"), TEXT("bHighlight"), TEXT("Tint")});
	for (const FString& Field : Names)
	{
		const FProperty* Value = FindFProperty<FProperty>(Control, *Field);
		const auto* Getter = FindFProperty<FDelegateProperty>(Control, *(Field + TEXT("Delegate")));
		if (!Test.TestTrue(TEXT("Matching UMG value and getter signature"), Value && Getter && Getter->SignatureFunction &&
			Value->SameType(Getter->SignatureFunction->GetReturnProperty()))) return nullptr;
		FEdGraphPinType Pin;
		if (!GetDefault<UEdGraphSchema_K2>()->ConvertPropertyToPinType(Value, Pin) ||
			!FBlueprintEditorUtils::AddMemberVariable(Screen, FName(*(TEXT("Source") + Field)), Pin,
				Field == TEXT("Score") ? TEXT("42") : TEXT(""))) return nullptr;
	}
	FKismetEditorUtilities::CompileBlueprint(Screen, EBlueprintCompileOptions::SkipSave);
	if (Screen->Status == BS_Error) return nullptr;
	if (!bExtra && FParse::Param(FCommandLine::Get(), TEXT("ClingUMGUnbound"))) return Screen;

	// Same editor record as selecting a property in the UMG Bind menu.
	// Only UMG can create the live binding. No BindUFunction or AddBinding here.
	for (const FString& Field : Names)
	{
		auto* Property = FindFProperty<FProperty>(Screen->SkeletonGeneratedClass, *(TEXT("Source") + Field));
		if (!Test.TestNotNull(TEXT("Source property on the outer Widget Blueprint"), Property)) return nullptr;
		FDelegateEditorBinding Binding;
		Binding.ObjectName = Label->GetName();
		Binding.PropertyName = FName(*Field);
		Binding.SourcePath = FEditorPropertyPath(TArray<FFieldVariant>{FFieldVariant(Property)});
		Binding.SourceProperty = Property->GetFName();
		UBlueprint::GetGuidFromClassByFieldName<FProperty>(Screen->SkeletonGeneratedClass, Binding.SourceProperty, Binding.MemberGuid);
		Binding.Kind = EBindingKind::Property;
		Screen->Bindings.Add(Binding);
	}
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(Screen);
	FKismetEditorUtilities::CompileBlueprint(Screen, EBlueprintCompileOptions::SkipSave);
	return Screen->Status == BS_Error ? nullptr : Screen;
}

static bool CheckScreen(FAutomationTestBase& Test, UWidgetBlueprint& Screen)
{
	auto* Class = Cast<UWidgetBlueprintGeneratedClass>(Screen.GeneratedClass);
	if (!Test.TestTrue(TEXT("UMG compiled the designer binding"), Class && Screen.Bindings.Num() >= 1 &&
		Class->Bindings.Num() == Screen.Bindings.Num())) return false;
	auto* World = GEditor->GetEditorWorldContext().World();
	TStrongObjectPtr<UUserWidget> Owner(NewObject<UUserWidget>(World, Class));
	Owner->Initialize();
	if (!Owner->WidgetTree) return false;
	auto* Label = Cast<UNativeWidgetHost>(Owner->WidgetTree->FindWidget(TEXT("ScoreLabel")));
	if (!Test.TestNotNull(TEXT("Instanced Script Blueprint in outer UserWidget"), Label) ||
		!CheckPair(Test, Label->GetClass())) return false;
	auto* Source = FindFProperty<FIntProperty>(Class, TEXT("SourceScore"));
	const auto* Target = FindFProperty<FDelegateProperty>(Label->GetClass(), TEXT("ScoreDelegate"));
	const auto* Delegate = Target->ContainerPtrToValuePtr<FScriptDelegate>(Label);
	if (!Test.TestTrue(TEXT("UMG bound the live delegate"), Source && Delegate->IsBound())) return false;
	Test.AddInfo(FString::Printf(TEXT("UMG binding %s -> %s.%s"), *Screen.GetPathName(),
		*GetNameSafe(Delegate->GetUObject()->GetClass()), *Delegate->GetFunctionName().ToString()));
	FEditorScriptExecutionGuard Guard;
	if (Screen.Bindings.Num() == 5)
	{
		auto* Caption = FindFProperty<FTextProperty>(Class, TEXT("SourceCaption"));
		auto* Fill = FindFProperty<FFloatProperty>(Class, TEXT("SourceFill"));
		auto* Highlight = FindFProperty<FBoolProperty>(Class, TEXT("SourcebHighlight"));
		auto* Tint = FindFProperty<FStructProperty>(Class, TEXT("SourceTint"));
		if (!Test.TestTrue(TEXT("Extra UMG source fields"), Caption && Fill && Highlight && Tint &&
			Tint->Struct == TBaseStructure<FLinearColor>::Get())) return false;
		Caption->SetPropertyValue_InContainer(Owner.Get(), FText::FromString(TEXT("Slate")));
		Fill->SetPropertyValue_InContainer(Owner.Get(), 0.25f);
		Highlight->SetPropertyValue_InContainer(Owner.Get(), true);
		*Tint->ContainerPtrToValuePtr<FLinearColor>(Owner.Get()) = FLinearColor(1.f, .75f, 0.f);
		int32 Flags = 0;
		auto* Probe = Label->FindFunction(TEXT("ReadFlags"));
		if (!Test.TestNotNull(TEXT("Probe on the real script class"), Probe)) return false;
		Label->ProcessEvent(Probe, &Flags);
		Test.AddInfo(FString::Printf(TEXT("Extra getter results (text=1 float=2 bool=4 color=8)=%d"), Flags));
		if (!Test.TestEqual(TEXT("Four extra getters returned the exact values"), Flags, 15)) return false;
	}
	// The last reference to the outer SObjectWidget releases its entire tree.
	const TSharedRef<SWidget> Root = Owner->TakeWidget();
	Root->SlatePrepass(1.f);
	auto Content = Label->GetContent();
	Test.AddInfo(FString::Printf(TEXT("UMG root=%s content=%s"), *Root->GetTypeAsString(),
		Content ? *Content->GetTypeAsString() : TEXT("none")));
	if (!Test.TestTrue(TEXT("Script rendered the label"), Content && Content->GetType() == TEXT("STextBlock"))) return false;
	auto Text = StaticCastSharedPtr<STextBlock>(Content);
	for (int32 Value : {37, 91, -5})
	{
		Source->SetPropertyValue_InContainer(Owner.Get(), Value);
		Text->UpdateAllAttributes();
		const FString Shown = Text->GetText().ToString();
		Test.AddInfo(FString::Printf(TEXT("UMG SourceScore=%d, STextBlock=%s"), Value, *Shown));
		if (!Test.TestEqual(TEXT("Same Slate label tracks UMG"), Shown, FString::FromInt(Value))) return false;
	}
	return true;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingWidgetBindingTest, "UECling.ScriptBlueprint.WidgetBinding",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingWidgetBindingTest::RunTest(const FString&)
{
	using namespace ClingWidgetBindingTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	FString Folder;
	const bool bSave = FParse::Value(FCommandLine::Get(), TEXT("ClingUMGSave="), Folder);
	if (bSave && (!FApp::IsUnattended() || !Folder.StartsWith(TEXT("/Game/ClingUMG_")) ||
		!FPackageName::IsValidLongPackageName(Folder))) return false;
	const bool bUnbound = FParse::Param(FCommandLine::Get(), TEXT("ClingUMGUnbound"));
	const FString Id = bSave ? FString() : FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FName ControlName(*(TEXT("SBP_ScoreLabel") + Id)), ScreenName(*(TEXT("WBP_ScoreBoard") + Id));
	const FString ControlPath = Folder / ControlName.ToString(), PropertyPath = Folder / ScreenName.ToString();
	const FString FunctionPath = Folder / TEXT("WBP_ScoreFormula");
	if (bSave && (FPackageName::DoesPackageExist(ControlPath) || FPackageName::DoesPackageExist(PropertyPath) ||
		(bUnbound && FPackageName::DoesPackageExist(FunctionPath)))) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Control(MakeControl(*this, bSave ? CreatePackage(*ControlPath) : GetTransientPackage(), ControlName));
	if (!Control || !CheckPair(*this, Control->GeneratedClass) || !CheckFallback(*this, Control->GeneratedClass)) return false;
	TStrongObjectPtr<UWidgetBlueprint> Screen(MakeScreen(*this, bSave ? CreatePackage(*PropertyPath) : GetTransientPackage(), ScreenName, Control->GeneratedClass));
	if (!Screen || (!bUnbound && !CheckScreen(*this, *Screen))) return false;
	if (!bSave) return true;
	if (!Save(*Control) || !Save(*Screen)) return false;
	if (!bUnbound) return true;
	auto* Formula = MakeScreen(*this, CreatePackage(*FunctionPath), TEXT("WBP_ScoreFormula"), Control->GeneratedClass);
	return Formula && Save(*Formula);
}


namespace ClingWidgetBindingTest
{
// Only after the real designer creates the binding graph. Use the standard
// Blueprint variable node and wire it to the int32 return pin.
static bool ConnectScore(UWidgetBlueprint& Screen)
{
	const auto* GraphPtr = Screen.FunctionGraphs.FindByPredicate([&](const UEdGraph* Graph)
	{
		return Graph && Graph->GetFName() == Screen.Bindings[0].FunctionName;
	});
	if (!GraphPtr) return false;
	UEdGraph* Graph = *GraphPtr;
	TArray<UK2Node_FunctionResult*> Results;
	Graph->GetNodesOfClass(Results);
	if (Results.Num() != 1) return false;
	auto* Return = Results[0]->FindPin(UEdGraphSchema_K2::PN_ReturnValue);
	if (!Return || Return->PinType.PinCategory != UEdGraphSchema_K2::PC_Int) return false;
	FGraphNodeCreator<UK2Node_VariableGet> Create(*Graph);
	auto* Getter = Create.CreateNode();
	Getter->VariableReference.SetSelfMember(TEXT("SourceScore"));
	Getter->NodePosX = Results[0]->NodePosX - 320;
	Getter->NodePosY = Results[0]->NodePosY + 135;
	Create.Finalize();
	if (!Graph->GetSchema()->TryCreateConnection(Getter->GetValuePin(), Return)) return false;
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&Screen);
	return true;
}

static TSharedPtr<SWidget> ScoreBinding(TSharedRef<SWindow> Window)
{
	TSharedPtr<SWidget> Title;
	if (!ClingViewTest::HasCompletionLabel(Window, TEXT("Score"), &Title)) return nullptr;
	for (auto Parent = Title; Parent && Parent->GetType() != TEXT("SDetailsView"); Parent = Parent->GetParentWidget())
	{
		if (auto* Children = Parent->GetChildren(); Children && Children->Num() > 1)
			if (auto Binding = ClingViewTest::Find(Parent.ToSharedRef(), TEXT("SPropertyBinding")))
				return ClingViewTest::Find(Binding.ToSharedRef(), TEXT("SComboButton"));
	}
	return nullptr;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingWidgetGetterTypesTest, "UECling.ScriptBlueprint.WidgetGetters",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingWidgetGetterTypesTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using namespace ClingWidgetBindingTest;
	auto* Package = GetTransientPackage();
	const FString Id = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	TStrongObjectPtr<UClingScriptBlueprint> Control(MakeControl(*this, Package, FName(*(TEXT("SBP_Multi") + Id)), true));
	if (!Control || !CheckPair(*this, Control->GeneratedClass)) return false;
	TStrongObjectPtr<UWidgetBlueprint> Screen(MakeScreen(*this, Package, FName(*(TEXT("WBP_Multi") + Id)), Control->GeneratedClass, true));
	return Screen && CheckScreen(*this, *Screen);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingWidgetDesignerTest, "UECling.ScriptBlueprint.WidgetDesigner",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingWidgetDesignerTest::RunTest(const FString&)
{
	using namespace ClingWidgetBindingTest;
	FString Folder, Dir;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingUMGDesigner="), Folder)) return true;
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("RenderOffscreen")) ||
		!Folder.StartsWith(TEXT("/Game/ClingUMG_")) || !FPackageName::IsValidLongPackageName(Folder) ||
		!FParse::Value(FCommandLine::Get(), TEXT("ClingUMGPictures="), Dir)) return false;
	const FString Asset = ScreenPath(Folder);
	auto* Screen = LoadObject<UWidgetBlueprint>(nullptr, *Asset);
	if (!TestTrue(TEXT("Unbound fixture"), Screen && Screen->WidgetTree && Screen->Bindings.IsEmpty())) return false;
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!Editors->OpenEditorForAsset(Screen, EToolkitMode::Standalone, nullptr, false)) return false;
	auto* Editor = Editors->FindEditorForAsset(Screen, false);
	if (!TestTrue(TEXT("Stock UMG designer"), Editor && Editor->GetEditorName() == TEXT("WidgetBlueprintEditor"))) return false;
	auto* Toolkit = static_cast<FWidgetBlueprintEditor*>(Editor);
	const bool bFunction = FParse::Param(FCommandLine::Get(), TEXT("ClingUMGFunction"));
	AddCommand(new FFunctionLatentCommand([this, Editors, Toolkit, Weak = MakeWeakObjectPtr(Screen), Dir,
		bFunction, Frames=0, Button=TSharedPtr<SComboButton>()]() mutable
	{
		auto* WBP = Weak.Get();
		if (!WBP || Editors->FindEditorForAsset(WBP, false) != Toolkit)
		{
			AddError(TEXT("UMG editor closed early"));
			return true;
		}
		bool bClose = true;
		ON_SCOPE_EXIT
		{
			if (bClose)
			{
				FSlateApplication::Get().DismissAllMenus();
				Button.Reset();
				WBP->GetOutermost()->SetDirtyFlag(false);
				Editors->CloseAllEditorsForAsset(WBP);
			}
		};
		++Frames;
		if (Frames == 12)
		{
			auto* Template = WBP->WidgetTree->FindWidget(TEXT("ScoreLabel"));
			if (!TestNotNull(TEXT("ScoreLabel in the designer hierarchy"), Template)) return true;
			auto Reference = Toolkit->GetReferenceFromTemplate(Template);
			Toolkit->SelectWidgets({ Reference }, false);
			auto Tab = Toolkit->GetTabManager()->GetOwnerTab();
			auto Window = Tab ? Tab->GetParentWindow() : nullptr;
			if (!Window) { AddError(TEXT("No designer window")); return true; }
			Window->Resize(FVector2D(1500, 900));
			auto Palette = ClingViewTest::Find(Window.ToSharedRef(), TEXT("SPaletteView"));
			if (Palette)
			{
				auto Search = ClingViewTest::Find(Palette.ToSharedRef(), TEXT("SSearchBox"));
				if (Search) StaticCastSharedPtr<SSearchBox>(Search)->SetText(FText::FromString(TEXT("Score")));
			}
		}
		if (Frames == 26 || Frames == 33 || Frames == 48 || Frames == 63)
		{
			auto Window = Toolkit->GetTabManager()->GetOwnerTab()->GetParentWindow().ToSharedRef();
			if (Frames == 26)
			{
				auto* Preview = Toolkit->GetPreview();
				auto* Child = Preview && Preview->WidgetTree ? Cast<UNativeWidgetHost>(Preview->WidgetTree->FindWidget(TEXT("ScoreLabel"))) : nullptr;
				AddInfo(TEXT("Designer content=") + (Child && Child->GetContent() ? Child->GetContent()->GetTypeAsString() : FString(TEXT("none"))));
				TestTrue(TEXT("WBP-first designer restored the script before preview"), Child && Child->GetContent() &&
					Child->GetContent()->GetType() == TEXT("STextBlock"));
				ClingViewTest::Capture(Window, Dir, TEXT("01-designer.png"));
				auto Palette = ClingViewTest::Find(Window, TEXT("SPaletteView"));
				TestTrue(TEXT("Script control offered in the native palette"), Palette &&
					ClingViewTest::HasCompletionLabel(Palette.ToSharedRef(), TEXT("SBP Score Label")));
				auto Combo = ScoreBinding(Window);
				if (!TestTrue(TEXT("Bind on the Score row"), Combo.IsValid())) return true;
				Button = StaticCastSharedPtr<SComboButton>(Combo);
				Button->SetIsOpen(true);
			}
			else if (Frames == 33)
			{
				auto Menu = Button->GetMenuWindow();
				if (!TestTrue(TEXT("UMG property menu"), Menu.IsValid())) return true;
				TArray<FColor> Pixels;
				FIntVector Size;
				if (FSlateApplication::Get().TakeScreenshot(Menu.ToSharedRef(), Pixels, Size) && Size.X > 0 && Size.Y > 0)
				{
					TArray64<uint8> PNG;
					FImageUtils::PNGCompressImageArray(Size.X, Size.Y, Pixels, PNG);
					FFileHelper::SaveArrayToFile(PNG, *(Dir / TEXT("02-menu.png")));
				}
				TSharedPtr<SWidget> Entry;
				if (bFunction ? !ClingViewTest::HasCompletionLabel(Menu.ToSharedRef(), TEXT("Create Binding"), &Entry)
					: (!ClingViewTest::HasCompletionLabel(Menu.ToSharedRef(), TEXT("Source Score"), &Entry) &&
						!ClingViewTest::HasCompletionLabel(Menu.ToSharedRef(), TEXT("SourceScore"), &Entry)))
				{
					AddError(TEXT("Binding action not offered by the designer"));
					return true;
				}
				while (Entry && Entry->GetType() != TEXT("SMenuEntryButton")) Entry = Entry->GetParentWidget();
				if (!TestTrue(TEXT("Designer source property menu entry"), Entry.IsValid())) return true;
				StaticCastSharedPtr<SButton>(Entry)->SimulateClick();
				Button.Reset();
			}
			else if (Frames == 48)
			{
				if (!TestTrue(TEXT("Designer wrote the binding"), WBP->Bindings.Num() == 1 &&
					WBP->Bindings[0].ObjectName == TEXT("ScoreLabel") && WBP->Bindings[0].PropertyName == TEXT("Score") &&
					(bFunction ? WBP->Bindings[0].Kind == EBindingKind::Function : WBP->Bindings[0].SourceProperty == TEXT("SourceScore")))) return true;
				if (bFunction && !TestTrue(TEXT("Wire the source to the generated int32 return pin"), ConnectScore(*WBP))) return true;
				AddInfo(TEXT("Designer binding=") + (bFunction ? WBP->Bindings[0].FunctionName : WBP->Bindings[0].SourceProperty).ToString());
				FKismetEditorUtilities::CompileBlueprint(WBP, EBlueprintCompileOptions::SkipSave);
			}
			else
			{
				ClingViewTest::Capture(Window, Dir, TEXT("03-bound.png"));
				if (!CheckScreen(*this, *WBP)) AddError(TEXT("Real designer binding did not execute"));
				else if (FParse::Param(FCommandLine::Get(), TEXT("ClingUMGStoreBinding")) && !HasAnyErrors())
					TestTrue(TEXT("Save this automation fixture with the new binding"), Save(*WBP, true));
				return true;
			}
		}
		bClose = false;
		return false;
	}));
	return true;
}


namespace ClingWidgetBindingTest
{
// Only read the displayed Slate text after normal game frames. No manual
// delegate execution, attribute refresh, layout pass or script compilation.
struct FPlay : IAutomationLatentCommand
{
	FPlay(FAutomationTestBase& InTest, UWidgetBlueprint* InScreen)
		: Test(InTest), Screen(InScreen) {}

	bool Update() override
	{
		UWorld* World = GEditor->PlayWorld;
		if (bClosing)
		{
			if (!World) return true;
			if (FPlatformTime::Seconds() < Deadline) return false;
			Test.AddError(TEXT("PIE did not stop"));
			return true;
		}
		if (FPlatformTime::Seconds() > Deadline)
		{
			Test.AddError(TEXT("Timed out waiting for PIE / Slate"));
			return Stop();
		}
		if (!World || !World->HasBegunPlay()) return false;
		if (!Owner.IsValid())
		{
			if (!Test.TestTrue(TEXT("Play world"), World->WorldType == EWorldType::PIE)) return Stop();
			Owner.Reset(CreateWidget<UUserWidget>(World, Screen->GeneratedClass.Get()));
			if (!Test.TestTrue(TEXT("Created WBP in PIE"), Owner.IsValid() && Owner->WidgetTree)) return Stop();
			Owner->AddToViewport();
			auto* Host = Cast<UNativeWidgetHost>(Owner->WidgetTree->FindWidget(TEXT("ScoreLabel")));
			if (!Test.TestTrue(TEXT("UserWidget instantiated the script control"), Host && Host->GetContent() &&
				Host->GetContent()->GetType() == TEXT("STextBlock"))) return Stop();
			Label = StaticCastSharedPtr<STextBlock>(Host->GetContent());
			auto* Target = FindFProperty<FDelegateProperty>(Host->GetClass(), TEXT("ScoreDelegate"));
			if (!Test.TestTrue(TEXT("Live PIE delegate"), Target &&
				Target->ContainerPtrToValuePtr<FScriptDelegate>(Host)->IsBound())) return Stop();
			Test.AddInfo(TEXT("PIE owner=") + Owner->GetPathName() + TEXT(" child=") + Host->GetClass()->GetPathName());
		}
		const int32 Values[] = {37, 91, -5};
		if (Frames == 0)
		{
			auto* Source = FindFProperty<FIntProperty>(Owner->GetClass(), TEXT("SourceScore"));
			if (!Test.TestNotNull(TEXT("Outer score"), Source)) return Stop();
			Source->SetPropertyValue_InContainer(Owner.Get(), Values[Index]);
		}
		if (++Frames < 8) return false;
		auto Text = Label.Pin();
		if (!Test.TestTrue(TEXT("Same Slate widget still alive"), Text.IsValid())) return Stop();
		const auto Shown = Text->GetText().ToString();
		Test.AddInfo(FString::Printf(TEXT("PIE frame=%llu SourceScore=%d STextBlock=%s"),
			static_cast<unsigned long long>(GFrameCounter), Values[Index], *Shown));
		if (!Test.TestEqual(TEXT("Automatic Slate frame update"), Shown, FString::FromInt(Values[Index]))) return Stop();
		FString Dir;
		if (FParse::Value(FCommandLine::Get(), TEXT("ClingUMGPictures="), Dir) && FParse::Param(FCommandLine::Get(), TEXT("RenderOffscreen")))
		{
			TArray<FColor> Pixels;
			FIntVector Size;
			if (FSlateApplication::Get().TakeScreenshot(Owner->TakeWidget(), Pixels, Size) && Size.X > 0 && Size.Y > 0)
			{
				TArray64<uint8> PNG;
				FImageUtils::PNGCompressImageArray(Size.X, Size.Y, Pixels, PNG);
				FFileHelper::SaveArrayToFile(PNG, *(Dir / FString::Printf(TEXT("pie-%d.png"), Index)));
			}
		}
		Frames = 0;
		if (++Index == UE_ARRAY_COUNT(Values)) return Stop();
		return false;
	}

	bool Stop()
	{
		Label.Reset();
		if (Owner.IsValid()) Owner->RemoveFromParent();
		Owner.Reset();
		bClosing = true;
		Deadline = FPlatformTime::Seconds() + 30.;
		if (GEditor->PlayWorld) GEditor->RequestEndPlayMap();
		return false;
	}

	FAutomationTestBase& Test;
	TStrongObjectPtr<UWidgetBlueprint> Screen;
	TStrongObjectPtr<UUserWidget> Owner;
	TWeakPtr<STextBlock> Label;
	double Deadline = FPlatformTime::Seconds() + 100.;
	int32 Frames = 0, Index = 0;
	bool bClosing = false;
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptWidgetPlayTest, "UECling.Play.WidgetBinding",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptWidgetPlayTest::RunTest(const FString&)
{
	FString Folder;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingUMGPlay="), Folder)) return true;
	if (!GEditor || GEditor->PlayWorld || !Folder.StartsWith(TEXT("/Game/ClingUMG_")) ||
		!FPackageName::IsValidLongPackageName(Folder)) return false;
	auto* Screen = LoadObject<UWidgetBlueprint>(nullptr, *ClingWidgetBindingTest::ScreenPath(Folder));
	if (!TestTrue(TEXT("Load the bound screen first"), Screen && Screen->WidgetTree && Screen->Bindings.Num() == 1)) return false;
	auto* Widget = Screen->WidgetTree->FindWidget(TEXT("ScoreLabel"));
	auto* BP = Widget ? Cast<UClingScriptBlueprint>(Widget->GetClass()->ClassGeneratedBy) : nullptr;
	if (!TestTrue(TEXT("Fresh process with script not yet restored"), BP && !BP->HasCompiledMethod())) return false;
	AddInfo(TEXT("Saved UMG source=") + (Screen->Bindings[0].Kind == EBindingKind::Function ?
		Screen->Bindings[0].FunctionName : Screen->Bindings[0].SourceProperty).ToString());
	ADD_LATENT_AUTOMATION_COMMAND(FStartPIECommand(false));
	FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<ClingWidgetBindingTest::FPlay>(*this, Screen));
	return true;
}

#endif
