// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0
#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/SClingScriptViews.h"
#include "Asset/SClingScriptBasePage.h"
#include "ClingScriptBlueprint.h"
#include "ClingScriptBlueprintGeneratedClass.h"
#include "Editor.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/ScopeExit.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "SlateWidgets/CppMultiLineEditableTextBox.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/Text/SMultiLineEditableText.h"

namespace ClingVirtualTest
{
static UClingScriptBlueprint* Create(UClass* Parent, const TCHAR* Name)
{
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = Parent;
	return Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), Name),
		RF_Transactional | RF_Transient, nullptr, GWarn));
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativeVirtualTest, "UECling.ScriptBlueprint.NativeVirtuals",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativeVirtualTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using ClingVirtualTest::Create;
	auto Build = [&](UClingScriptBlueprint& BP, const FString& Text)
	{
		FClingScriptDocument::SetDraft(BP, Text);
		FString Error;
		if (FClingScriptDocument::Compile(BP, Error)) return true;
		AddError(Error);
		return false;
	};
	auto Spawn = [](UClass* Class)
	{
		FActorSpawnParameters Params;
		Params.ObjectFlags |= RF_Transient;
		Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		auto* World = GEditor->GetEditorWorldContext().World();
		return World ? World->SpawnActor<AActor>(Class, Params) : nullptr;
	};
	TStrongObjectPtr<UClingScriptBlueprint> Base(Create(AActor::StaticClass(), TEXT("BP_VirtualBase")));
	if (!Base) return false;
	const FString Root = TEXT(
		"UCLASS(Blueprintable)\nclass AVirtualBase : public AActor\n{\nGENERATED_BODY()\npublic:\n"
		"int32 Built = 0;\n"
		"virtual int32 Score(int32 Value) const { return Value + 10; }\n"
		"void OnConstruction(const FTransform& Transform) override { Super::OnConstruction(Transform); Built = 7; }\n"
		"virtual bool ShouldTickIfViewportsOnly() const override { return Built == 7 && StaticClass() != nullptr; }\n"
		"void GetSimpleCollisionCylinder(float& Radius, float& Height) const override { Radius = Score(2); Height = Built; }\n"
		"UFUNCTION(BlueprintCallable) int32 Evaluate(int32 Value) { return Score(Value); }\n};");
	if (!Build(*Base, Root)) return false;
	if (!TestTrue(TEXT("Non-reflected C++ overrides have slots but no graphs"),
		Base->CompilationLayout()->Virtuals.Num() == 4 && !Base->GeneratedClass->FindFunctionByName(TEXT("Score")) &&
		!Base->GeneratedClass->FindFunctionByName(TEXT("GetSimpleCollisionCylinder")) &&
		!Base->GeneratedClass->FindFunctionByName(TEXT("ShouldTickIfViewportsOnly")))) return false;
	AActor* Original = Spawn(Base->GeneratedClass);
	if (!Original) return false;
	ON_SCOPE_EXIT { Original->Destroy(); };
	auto Check = [&](AActor* Instance, int32 Expected, const TCHAR* Step)
	{
		// Enter first from native UE code with no active script frame.
		float Radius = 0, Height = 0;
		Instance->GetSimpleCollisionCylinder(Radius, Height);
		int32 Result = 0;
		const bool bTick = Instance->ShouldTickIfViewportsOnly();
		const bool bCalled = Base->InvokeMethod(Instance, 2, Result);
		AddInfo(FString::Printf(TEXT("%s native=%.0f construction=%.0f tick=%d reflected=%d"),
			Step, Radius, Height, bTick, Result));
		return TestTrue(Step, Radius == Expected && Height == 7 && bTick && bCalled && Result == Expected);
	};
	if (!Check(Original, 12, TEXT("Base V1"))) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Create(Base->GeneratedClass, TEXT("BP_VirtualChild")));
	if (!Child) return false;
	const FString Derived = Child->MethodDocument.Replace(TEXT("};"), TEXT(
		"int32 Score(int32 Amount) const override { return Super::Score(Amount) + 100; }\n};"));
	if (!Build(*Child, Derived)) return false;
	AActor* Leaf = Spawn(Child->GeneratedClass);
	if (!Leaf) return false;
	ON_SCOPE_EXIT { Leaf->Destroy(); };
	if (!Check(Leaf, 112, TEXT("Child V1 through AActor* and parent virtual"))) return false;
	const auto Old = Base->CompilationLayout();
	if (!Build(*Base, Root.Replace(TEXT("+ 10;"), TEXT("+ 30;"))) ||
		!TestTrue(TEXT("Body-only edits retain the vtable contract"), Old->Matches(*Base->CompilationLayout())) ||
		!Check(Original, 32, TEXT("Same base instance V2")) || !Check(Leaf, 132, TEXT("Same child, new Super"))) return false;
	const FString Updated = Derived.Replace(TEXT("+ 100;"), TEXT("+ 200;"));
	if (!Build(*Child, Updated) || !Check(Leaf, 232, TEXT("Same child V2"))) return false;
	FString Error;
	FClingScriptDocument::SetDraft(*Child, Updated.Replace(TEXT(" const override"), TEXT(" override")));
	if (!TestFalse(TEXT("Wrong const cannot override"), FClingScriptDocument::Compile(*Child, Error)) ||
		!TestTrue(TEXT("Clang reported the failed override"), Error.Contains(TEXT("override"))) ||
		!TestTrue(TEXT("Diagnostic points to the script declaration"), Error.Contains(Child->GetName() + TEXT(".Score.cpp"))) ||
		!Check(Leaf, 232, TEXT("Rejected edit kept V2"))) return false;
	FClingScriptDocument::SetDraft(*Child, Updated.Replace(TEXT("};"), TEXT("void Tick(float DeltaSeconds) {}\n};")));
	if (!TestFalse(TEXT("Implicit native override cannot bypass stable dispatch"),
		FClingScriptDocument::Compile(*Child, Error)) || !TestTrue(TEXT("Explicit override diagnostic"), Error.Contains(TEXT("override"))) ||
		!Check(Leaf, 232, TEXT("Unmarked override kept V2"))) return false;
	FClingScriptDocument::SetDraft(*Child, Updated);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptBasePageTest, "UECling.ScriptBlueprint.BasePage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptBasePageTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using EView = SClingScriptViews::EView;
	using ClingVirtualTest::Create;
	TStrongObjectPtr<UClingScriptBlueprint> Base(Create(AActor::StaticClass(), TEXT("BP_BaseBrowser")));
	if (!Base) return false;
	const auto View = SNew(SClingScriptViews, Base.Get());
	View->SwitchTo(EView::Text);
	if (!View->Code) return false;
	const auto Editor = View->Code;
	const FString Initial = Editor->GetText().ToString();
	Editor->SetText(FText::FromString(Initial + TEXT("\nvoid unfinished(")));
	View->JumpTo(1, 3);
	const FTextLocation Cursor = Editor->GetCursorLocation();
	const FString Draft = Base->MethodDraft;
	const double Start = FPlatformTime::Seconds();
	View->SwitchTo(EView::Base);
	const auto Page = View->BasePage;
	if (!Page) return false;
	const auto& Native = Page->Source;
	AddInfo(FString::Printf(TEXT("Base source %s, %d candidates in %.1f ms"),
		*Native.Path, Native.Methods.Num(), (FPlatformTime::Seconds() - Start) * 1000));
	auto Find = [](const FClingScriptBaseSource& Display, const TCHAR* Name)
	{
		return Display.Methods.IndexOfByPredicate([&](const auto& Row) { return Row.Signature.Name.Equals(Name, ESearchCase::CaseSensitive); });
	};
	if (!TestTrue(TEXT("Native source is read-only even with a broken child draft"),
		!Page->bValidDraft && !Native.bScript && Native.bHasSource && Native.Name == TEXT("AActor") &&
		Page->Code->GetTextWidget()->IsTextReadOnly() && Native.Text.Contains(TEXT("class AActor :")) &&
		Find(Native, TEXT("Tick")) != INDEX_NONE && Find(Native, TEXT("BeginPlay")) != INDEX_NONE &&
		Find(Native, TEXT("OnConstruction")) != INDEX_NONE && Find(Native, TEXT("GetSimpleCollisionCylinder")) != INDEX_NONE &&
		Find(Native, TEXT("AsyncPhysicsTickActor")) == INDEX_NONE && Find(Native, TEXT("BeginDestroy")) == INDEX_NONE &&
		Find(Native, TEXT("GetActorEyesViewPoint")) == INDEX_NONE && Find(Native, TEXT("GetSimpleCollisionRadius")) == INDEX_NONE)) return false;
	FClingScriptDocument Unsafe;
	FString Why;
	if (!TestTrue(TEXT("Unsafe lifecycle entry is rejected even when typed by hand"),
		!FClingScriptDocument::Parse(*Base, Initial.Replace(TEXT("};"), TEXT("void BeginDestroy() override {}\n};")), Unsafe, Why) &&
		Why.Contains(TEXT("game-thread")))) return false;
	Page->Reveal(Find(Native, TEXT("Tick")));
	if (!TestTrue(TEXT("The source selects the declaration, not the preceding comment"),
		!Page->CanAddOverride() && Page->Selection.ToString().Contains(TEXT("void Tick(")) &&
		Page->Code->GetTextWidget()->GetSelectedText().ToString().Contains(TEXT("void Tick(")))) return false;
	Page->Select(UObject::StaticClass());
	if (!TestTrue(TEXT("Can browse to UObject"), Page->Source.Name == TEXT("UObject") && Page->Source.bHasSource)) return false;
	View->SwitchTo(EView::Text);
	if (!TestTrue(TEXT("Browsing does not touch the draft editor or selection"),
		!View->BasePage && View->Code == Editor && Cursor == Editor->GetCursorLocation() && Draft == Base->MethodDraft &&
		Base->bHasMethodDraft && Editor->GetText().ToString() == Draft)) return false;
	Editor->SetText(FText::FromString(Initial));
	View->SwitchTo(EView::Members);
	View->BeginAdd(SClingScriptViews::CppFunctions);
	if (!View->NewName) return false;
	View->NewName->SetText(INVTEXT("RefreshSignal"));
	View->bNewCppVirtual = true;
	View->AddMember();
	if (!TestTrue(TEXT("Create virtual C++ method"), Base->MethodDraft.Contains(TEXT("virtual void RefreshSignal()")))) return false;
	View->SwitchTo(EView::Base);
	const auto Picker = View->BasePage;
	if (!Picker) return false;
	Picker->Filter->SetText(INVTEXT("ShouldTick"));
	const int32 ShouldTick = Find(Picker->Source, TEXT("ShouldTickIfViewportsOnly"));
	if (!TestTrue(TEXT("Select an overridable declaration"), ShouldTick != INDEX_NONE)) return false;
	Picker->Reveal(ShouldTick);
	if (!TestTrue(TEXT("Enable override for the selected signature"), Picker->CanAddOverride())) return false;
	Picker->Override();
	if (!TestTrue(TEXT("Native override is drafted, never auto-published"),
		!View->BasePage && Base->MethodDraft.Contains(TEXT("bool ShouldTickIfViewportsOnly() const override")) &&
		Base->MethodDraft.Contains(TEXT("return Super::ShouldTickIfViewportsOnly();")) &&
		!Base->MethodDocument.Contains(TEXT("ShouldTickIfViewportsOnly")))) return false;
	FString Error;
	if (!FClingScriptDocument::Compile(*Base, Error)) { AddError(Error); return false; }
	const FString Published = Base->MethodDocument;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Create(Base->GeneratedClass, TEXT("BP_BaseBrowserChild")));
	if (!Child) return false;
	const auto Derived = SNew(SClingScriptViews, Child.Get());
	FClingScriptDocument::SetDraft(*Base, Published + TEXT("Unpublished!"));
	Derived->SwitchTo(EView::Base);
	const auto Parent = Derived->BasePage;
	if (!TestTrue(TEXT("An SBP parent shows its published source, not the unfinished parent draft"), Parent &&
		Parent->Source.bScript && Parent->Source.Text == Published && Parent->Source.Path == Base->GetPathName())) return false;
	const int32 Signal = Find(Parent->Source, TEXT("RefreshSignal"));
	if (!TestTrue(TEXT("Script virtual is listed"), Signal != INDEX_NONE)) return false;
	Parent->Reveal(Signal);
	Parent->Override();
	if (!TestTrue(TEXT("Script override calls Super and leaves the parent draft intact"),
		Child->MethodDraft.Contains(TEXT("void RefreshSignal() override")) &&
		Child->MethodDraft.Contains(TEXT("Super::RefreshSignal();")) && Base->MethodDraft == Published + TEXT("Unpublished!"))) return false;
	if (!FClingScriptDocument::Compile(*Child, Error)) { AddError(Error); return false; }
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingVirtualLayoutTest, "UECling.ScriptBlueprint.VirtualLayout",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingVirtualLayoutTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using ClingVirtualTest::Create;
	auto Build = [&](UClingScriptBlueprint& BP, const FString& Text)
	{
		FClingScriptDocument::SetDraft(BP, Text);
		FString Error;
		if (FClingScriptDocument::Compile(BP, Error)) return true;
		AddError(Error);
		return false;
	};
	TStrongObjectPtr<UClingScriptBlueprint> Base(Create(UObject::StaticClass(), TEXT("BP_LayoutBase")));
	if (!Base) return false;
	const FString Root = Base->MethodDocument.Replace(TEXT("UCLASS()"), TEXT("UCLASS(Blueprintable)")).Replace(TEXT("};"), TEXT(
		"UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 Bias = 5;\n"
		"virtual int32 Score(int32 Value) const { return Bias + Value; }\n"
		"virtual FString Label(const FString& Prefix) const { return Prefix + TEXT(\"A\"); }\n"
		"UFUNCTION(BlueprintCallable) int32 Evaluate(int32 Value) { return Score(Value) + Label(TEXT(\"X\")).Len(); }\n};"));
	if (!Build(*Base, Root)) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Middle(Create(Base->GeneratedClass, TEXT("BP_LayoutMiddle")));
	if (!Middle || !Build(*Middle, Middle->MethodDocument.Replace(TEXT("UCLASS()"), TEXT("UCLASS(Blueprintable)"))
		.Replace(TEXT("};"), TEXT("int32 Score(int32 Value) const override { return Super::Score(Value) + 20; }\n};")))) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Create(Middle->GeneratedClass, TEXT("BP_LayoutChild")));
	if (!Child || !Build(*Child, Child->MethodDocument.Replace(TEXT("UCLASS()"), TEXT("UCLASS(Blueprintable)"))
		.Replace(TEXT("};"), TEXT("FString Label(const FString& Prefix) const override final { return Super::Label(Prefix) + TEXT(\"B\"); }\n};")))) return false;
	TStrongObjectPtr<UBlueprint> K2(FKismetEditorUtilities::CreateBlueprint(Child->GeneratedClass, GetTransientPackage(),
		MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("BP_LayoutK2")), BPTYPE_Normal,
		UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), TEXT("ClingVirtualLayout")));
	if (!K2 || !K2->GeneratedClass) return false;
	TStrongObjectPtr<UObject> Live(NewObject<UObject>(GetTransientPackage(), K2->GeneratedClass));
	const auto* Bias = FindFProperty<FIntProperty>(Base->GeneratedClass, TEXT("Bias"));
	if (!Bias || !Live) return false;
	Bias->SetPropertyValue_InContainer(Live.Get(), 10);
	int32 Value = 0;
	if (!TestTrue(TEXT("Three script levels and K2 before vtable change"),
		Base->InvokeMethod(Live.Get(), 4, Value) && Value == 37)) return false;
	const FString Insert = TEXT("virtual int32 PaddingSlot() const { return 100; }\nvirtual int32 Score");
	const FString Edited = Root.Replace(TEXT("virtual int32 Score"), *Insert)
		.Replace(TEXT("return Bias + Value;"), TEXT("return Bias + Value + PaddingSlot();"));
	const FString Draft = Middle->MethodDocument + TEXT("\n// unsaved changes\n");
	FClingScriptDocument::SetDraft(*Middle, Draft);
	for (const bool bInsert : {true, false})
	{
		const auto Before = Base->CompilationLayout();
		int32 Count = 0;
		const auto Handle = FCoreUObjectDelegates::OnObjectsReinstanced.AddLambda(
			[&](const FCoreUObjectDelegates::FReplacementObjectMap& Map)
			{
				if (UObject* New = Map.FindRef(Live.Get())) { Live.Reset(New); ++Count; }
			});
		const bool bBuilt = Build(*Base, bInsert ? Edited : Root);
		FCoreUObjectDelegates::OnObjectsReinstanced.Remove(Handle);
		if (!bBuilt) return false;
		const auto After = Base->CompilationLayout();
		if (!TestTrue(TEXT("Changing only vtable order is structural, never reuse a stale slot"),
			Count > 0 && Before->Size == After->Size && !After->Matches(*Before) &&
			IsValid(Live.Get()) && Live->GetClass() == K2->GeneratedClass && Middle->MethodDraft == Draft)) return false;
		CollectGarbage(RF_NoFlags);
		if (!TestTrue(TEXT("New vtable, same reflected state, descendant drafts untouched"),
			Base->InvokeMethod(Live.Get(), 4, Value) && Value == (bInsert ? 137 : 37))) return false;
		AddInfo(FString::Printf(TEXT("Virtual slots %d -> %d; size %d; K2 replacements %d; result %d"),
			Before->Virtuals.Num(), After->Virtuals.Num(), After->Size, Count, Value));
	}
	return true;
}

#endif
