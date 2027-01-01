#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingMethodDeclarationReader.h"
#include "Asset/ClingScriptBlueprintEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingScriptVariableDetails.h"
#include "Asset/ClingViewTestUtils.h"
#include "Asset/SClingScriptViews.h"
#include "BlueprintEditorTabs.h"
#include "ClingScriptBlueprint.h"
#include "Components/ActorComponent.h"
#include "Components/Widget.h"
#include "EdGraphSchema_K2.h"
#include "Editor.h"
#include "GameFramework/Actor.h"
#include "IDetailsView.h"
#include "IDetailTreeNode.h"
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
#include "IPropertyRowGenerator.h"
#include "PropertyEditorModule.h"
#endif
#include "ISinglePropertyView.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "PropertyHandle.h"
#include "SGraphActionMenu.h"
#include "SKismetInspector.h"
#include "StructUtils/PropertyBag.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/SavePackage.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Input/SEditableTextBox.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingMetadataCatalogTest, "UECling.ScriptBlueprint.MetadataCatalog",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingMetadataCatalogTest::RunTest(const FString&)
{
	namespace Catalog = ClingPropertyMetadata;
	using E = Catalog::EInput;
	constexpr uint64 Writable = CPF_Edit | CPF_BlueprintVisible;
	TMap<FName, FString> Meta;
	TArray<Catalog::FOption> Options;
	TSet<FString> Visited;
	const UClass* Owner = UActorComponent::StaticClass();
	auto Select = [&](const TCHAR* Type, uint64 Flags)
	{
		FEdGraphPinType Pin;
		FString Error;
		if (!ClingScriptMethodEditor::MakeFieldPin(Type, Pin, Error))
		{
			AddError(FString(Type) + TEXT(" - ") + Error);
			return false;
		}
		Options = Catalog::Describe(Pin, Flags, Meta, Owner);
		TSet<FName> Keys;
		for (const auto& Option : Options)
		{
			const FName Name(*Option.Key);
			if (Keys.Contains(Name) || Option.Help.IsEmpty() || Option.Section.IsEmpty())
				AddError(FString(Type) + TEXT(" - duplicate or incomplete entry ") + Option.Key);
			Keys.Add(Name);
			if ((!Option.Initial.IsEmpty() || Option.Input == E::Flag) && !Catalog::Validate(Option, Option.Initial, Meta, Error))
				AddError(Error);
			if (Visited.Contains(Option.Key)) continue;
			Visited.Add(Option.Key);
			// Exercise the actual declaration writer and reader for every distinct spelling.
			using EEdit = FClingScriptPropertyEdit::EAction;
			const bool bFlag = Option.Input == E::Flag;
			const FString Value = bFlag || !Option.Initial.IsEmpty() ? Option.Initial :
				Option.Input == E::Text ? TEXT("Custom, (A)") : TEXT("1");
			FString Updated;
			if (!FClingScriptPropertyEdit{bFlag ? EEdit::SetFlag : EEdit::SetValue, Option.Key, Value}
				.Apply(TEXT("UPROPERTY(EditAnywhere)"), Updated, Error)) { AddError(Error); return false; }
			FClingMethodDeclarationReader Reader(Updated, Error);
			FClingPropertySpecifiers Parsed;
			if (!Reader.Expect(TEXT("UPROPERTY")) || !Parsed.Read(Reader, FClingPropertySpecifiers::EOwner::ScriptBlueprint) ||
				!Parsed.Metadata.Contains(Name) || !Parsed.Metadata.FindRef(Name).Equals(Value, ESearchCase::CaseSensitive))
			{
				AddError(Updated + TEXT(" round trip failed. ") + Error);
				return false;
			}
		}
		return true;
	};
	auto Expect = [&](const TCHAR* Key, bool bExpected = true)
	{
		TestEqual(Key, Catalog::Find(Options, Key) != nullptr, bExpected);
	};
	auto Check = [&](const TCHAR* Key, const TCHAR* Value, bool bValid)
	{
		FString Error;
		const auto* Option = Catalog::Find(Options, Key);
		if (TestNotNull(Key, Option))
		{
			TestEqual(FString(Key) + TEXT(" / ") + Value, Catalog::Validate(*Option, Value, Meta, Error), bValid);
			TestEqual(TEXT("Rejected inputs explain the error"), Error.IsEmpty(), bValid);
		}
	};
	if (!Select(TEXT("int32"), Writable)) return false;
	Expect(TEXT("ClampMax")); Expect(TEXT("ArrayClamp")); Expect(TEXT("BitmaskEnum"), false);
	Expect(TEXT("EditConditionHides"), false); Expect(TEXT("ExposeOnSpawn")); Expect(TEXT("BlueprintPrivate"));
	Check(TEXT("ExposeOnSpawn"), TEXT("false"), false);
	Check(TEXT("Multiple"), TEXT("2"), true);
	Check(TEXT("Multiple"), TEXT("0"), false);
	Check(TEXT("Multiple"), TEXT("oops"), false);
	Check(TEXT("ClampMax"), TEXT("2.5"), false);
	Check(TEXT("ClampMin"), TEXT("-8"), true);
	Check(TEXT("ClampMax"), TEXT("2147483648"), false);
	Check(TEXT("Units"), TEXT("cm"), true);
	Check(TEXT("Units"), TEXT("nonsense"), false);
	if (!Select(TEXT("uint8"), Writable)) return false;
	Check(TEXT("ClampMin"), TEXT("-1"), false);
	Check(TEXT("ClampMax"), TEXT("255"), true);
	Check(TEXT("Multiple"), TEXT("256"), false);
	if (!Select(TEXT("int64"), Writable)) return false;
	Check(TEXT("ClampMin"), TEXT("-9223372036854775808"), true);
	Check(TEXT("ClampMax"), TEXT("9223372036854775807"), true);
	Check(TEXT("ClampMax"), TEXT("9223372036854775808"), false);
	Meta = {{TEXT("ClampMin"), TEXT("2")}, {TEXT("EditCondition"), TEXT("bEnabled")}, {TEXT("Units"), TEXT("cm")}};
	if (!Select(TEXT("double"), Writable | CPF_DisableEditOnInstance)) return false;
	Expect(TEXT("EditConditionHides")); Expect(TEXT("HideEditConditionToggle")); Expect(TEXT("ForceUnits"), false);
	Expect(TEXT("ExposeOnSpawn"), false); Expect(TEXT("MaxFractionalDigits")); Expect(TEXT("Multiple"), false);
	Check(TEXT("ClampMax"), TEXT("2.5"), true);
	Check(TEXT("ClampMax"), TEXT("1"), false);
	Check(TEXT("ClampMax"), TEXT("NaN"), false);
	Check(TEXT("NoSpinbox"), TEXT("true"), true);
	Check(TEXT("NoSpinbox"), TEXT("no"), false);
	Meta = {{TEXT("Bitmask"), {}}, {TEXT("BitmaskEnum"), TEXT("EFlags")}, {TEXT("ValidEnumValues"), TEXT("First")}};
	if (!Select(TEXT("int32"), 0)) return false;
	Expect(TEXT("BitmaskEnum")); Expect(TEXT("ClampMax"), false); Expect(TEXT("InvalidEnumValues"), false);
	Expect(TEXT("BlueprintPrivate"), false); Expect(TEXT("ExposeOnSpawn"), false);
	Meta.Reset();
	if (!Select(TEXT("bool"), Writable)) return false;
	Expect(TEXT("InlineEditConditionToggle")); Expect(TEXT("MultiLine"), false);
	if (!Select(TEXT("TArray<int32>"), Writable)) return false;
	Expect(TEXT("EditFixedOrder")); Expect(TEXT("NoElementDuplicate")); Expect(TEXT("TitleProperty"), false);
	Expect(TEXT("ClampMin"), false); Expect(TEXT("GetOptions"), false);
	if (!Select(TEXT("TArray<FVector>"), Writable)) return false;
	Expect(TEXT("TitleProperty")); Expect(TEXT("MakeEditWidget"), false);
	if (!Select(TEXT("TSet<FName>"), Writable)) return false;
	Expect(TEXT("GetOptions")); Expect(TEXT("EditFixedOrder"), false); Expect(TEXT("TitleProperty"), false);
	if (!Select(TEXT("TMap<FName, int32>"), Writable)) return false;
	Expect(TEXT("GetKeyOptions")); Expect(TEXT("GetValueOptions"), false); Expect(TEXT("GetOptions"), false);
	Expect(TEXT("ReadOnlyKeys")); Expect(TEXT("ForceInlineRow")); Expect(TEXT("NoElementDuplicate"), false);
	if (!Select(TEXT("TMap<int32, FString>"), Writable)) return false;
	Expect(TEXT("GetValueOptions")); Expect(TEXT("GetKeyOptions"), false); Expect(TEXT("Bitmask"), false);
	if (!Select(TEXT("FString"), Writable)) return false;
	Expect(TEXT("GetOptions")); Expect(TEXT("AllowedCharacters")); Expect(TEXT("MaxLength"));
	if (!Select(TEXT("FText"), Writable)) return false;
	Expect(TEXT("MultiLine")); Expect(TEXT("GetOptions"), false); Expect(TEXT("UniqueIdWhenEditedOnDefault"));
	if (!Select(TEXT("FLinearColor"), Writable)) return false;
	Expect(TEXT("sRGB")); Expect(TEXT("HideAlphaChannel")); Expect(TEXT("ClampMin"), false);
	if (!Select(TEXT("FVector"), Writable)) return false;
	Expect(TEXT("ShowNormalize")); Expect(TEXT("ClampMin")); Expect(TEXT("MakeEditWidget")); Expect(TEXT("ColorGradingMode"), false);
	if (!Select(TEXT("FVector4"), Writable)) return false;
	Check(TEXT("ColorGradingMode"), TEXT("contrast"), true);
	Check(TEXT("ColorGradingMode"), TEXT("bad"), false);
	Meta = {{TEXT("ColorGradingMode"), TEXT("gain")}};
	if (!Select(TEXT("FVector4"), Writable)) return false;
	Expect(TEXT("ShowNormalize"), false);
	Meta.Reset();
	if (!Select(TEXT("TSubclassOf<AActor>"), Writable)) return false;
	Expect(TEXT("OnlyPlaceable")); Expect(TEXT("MustImplement")); Expect(TEXT("AllowedClasses"));
	Expect(TEXT("AssetBundles"), false); Expect(TEXT("DisplayThumbnail"), false);
	if (!Select(TEXT("TSoftObjectPtr<UObject>"), Writable)) return false;
	Expect(TEXT("AllowedClasses")); Expect(TEXT("MustImplement"), false);
	Expect(TEXT("DisplayThumbnail")); Expect(TEXT("AssetBundles")); Expect(TEXT("Untracked"));
	Check(TEXT("ThumbnailSize"), TEXT("X=64 Y=64"), true);
	Check(TEXT("ThumbnailSize"), TEXT("X=0 Y=-1"), false);
	if (!Select(TEXT("TSoftClassPtr<AActor>"), Writable)) return false;
	Expect(TEXT("AllowAbstract")); Expect(TEXT("AssetBundles")); Expect(TEXT("DisplayThumbnail"), false);
	if (!Select(TEXT("TObjectPtr<AActor>"), Writable)) return false;
	Expect(TEXT("MustBeLevelActor")); Expect(TEXT("ShowInnerProperties")); Expect(TEXT("DisplayThumbnail"), false);
	Meta = {{TEXT("EditInline"), {}}};
	if (!Select(TEXT("TObjectPtr<UObject>"), Writable)) return false;
	Expect(TEXT("NoEditInline")); Expect(TEXT("AllowEditInlineCustomization")); Expect(TEXT("ObjectMustImplement"));
	Meta = {{TEXT("DeprecatedProperty"), {}}};
	if (!Select(TEXT("ESpawnActorCollisionHandlingMethod"), Writable)) return false;
	Expect(TEXT("InvalidEnumValues")); Expect(TEXT("ValidEnumValues")); Expect(TEXT("DeprecationMessage")); Expect(TEXT("Bitmask"), false);
	Meta.Reset();
	if (!Select(TEXT("FFilePath"), Writable)) return false;
	Expect(TEXT("FilePathFilter")); Expect(TEXT("RelativeToGameDir")); Expect(TEXT("ContentDir"), false);
	if (!Select(TEXT("FDirectoryPath"), Writable)) return false;
	Expect(TEXT("ContentDir")); Expect(TEXT("FilePathFilter"), false); Expect(TEXT("RelativeToGameContentDir"));
	if (!Select(TEXT("FSoftObjectPath"), Writable)) return false;
	Expect(TEXT("MetaClass")); Expect(TEXT("DisplayThumbnail")); Expect(TEXT("BlueprintBaseOnly"), false);
	if (!Select(TEXT("FSoftClassPath"), Writable)) return false;
	Expect(TEXT("MetaClass")); Expect(TEXT("MustImplement")); Expect(TEXT("DisplayThumbnail"), false);
	if (!Select(TEXT("FDataTableRowHandle"), Writable)) return false;
	Expect(TEXT("RowType")); Expect(TEXT("RowPreviewProperty"));
	if (!Select(TEXT("FGameplayTag"), Writable)) return false;
	Expect(TEXT("Categories"));
	if (!Select(TEXT("FComponentReference"), Writable)) return false;
	Expect(TEXT("UseComponentPicker")); Expect(TEXT("AllowAnyActor"), false);
	Meta = {{TEXT("UseComponentPicker"), {}}};
	if (!Select(TEXT("FComponentReference"), Writable)) return false;
	Expect(TEXT("AllowAnyActor")); Expect(TEXT("AllowedClasses"));
	Meta = {{TEXT("BaseStruct"), TEXT("/Script/CoreUObject.Vector")}, {TEXT("AllowedClasses"), TEXT("/Script/CoreUObject.Vector")}};
	if (!Select(TEXT("FInstancedStruct"), Writable)) return false;
	Expect(TEXT("StructTypeConst")); Expect(TEXT("ExcludeBaseStruct")); Expect(TEXT("ExcludeChildStructs"));
	Meta.Reset();
	// Stock 5.8 does not mark this struct BlueprintType. Let K2 decide,
	// including on source builds where the engine version alone is ambiguous.
	if (UEdGraphSchema_K2::IsAllowableBlueprintVariableType(FInstancedPropertyBag::StaticStruct()))
	{
		if (!Select(TEXT("FInstancedPropertyBag"), Writable)) return false;
		Expect(TEXT("AllowContainers")); Expect(TEXT("DefaultType")); Expect(TEXT("ChildRowFeatures")); Expect(TEXT("BaseStruct"), false);
	}
	else
	{
		FEdGraphPinType Bag;
		FString Reason;
		TestFalse(TEXT("Keep K2's restriction on non-Blueprint property bags"),
			ClingScriptMethodEditor::MakeFieldPin(TEXT("FInstancedPropertyBag"), Bag, Reason));
	}
	Expect(TEXT("DesignerRebuild"), false);
	Owner = UWidget::StaticClass();
	if (!Select(TEXT("int32"), Writable)) return false;
	Expect(TEXT("DesignerRebuild")); Expect(TEXT("IsBindableEvent"), false);
	if (!Select(TEXT("UWidget::FGetInt32"), 0)) return false;
	Expect(TEXT("DesignerRebuild")); Expect(TEXT("IsBindableEvent")); Expect(TEXT("ClampMax"), false);
	AddInfo(FString::Printf(TEXT("Distinct context-sensitive presets exercised: %d"), Visited.Num()));
	TArray<FString> Keys = Visited.Array();
	Keys.Sort();
	AddInfo(FString(TEXT("Validated metadata names: ")) + FString::Join(Keys, TEXT(",")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingPropertyEditTest, "UECling.ScriptBlueprint.PropertyEdit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingPropertyEditTest::RunTest(const FString&)
{
	using E = FClingScriptPropertyEdit::EAction;
	FString Text = TEXT("UPROPERTY(BlueprintReadWrite, /* before */ EditAnywhere, meta = (ToolTip = \"a, b\", Flag /* keep */, ClampMin=0))");
	auto Edit = [&](E Action, FString Key, FString Value = FString())
	{
		FString Out, Error;
		if (!FClingScriptPropertyEdit{Action, Key, Value}.Apply(Text, Out, Error)) { AddError(Error); return false; }
		Text = MoveTemp(Out);
		return true;
	};
	if (!Edit(E::EnableSpecifier, TEXT("VisibleDefaultsOnly")) || !Edit(E::EnableSpecifier, TEXT("BlueprintReadOnly")) ||
		!Edit(E::SetValue, TEXT("ClampMin"), TEXT("-12")) || !Edit(E::RemoveMetadata, TEXT("Flag"))) return false;
	TestTrue(TEXT("Surgical access and numeric edits preserve strings and comments"),
		Text.Contains(TEXT("BlueprintReadOnly, /* before */ VisibleDefaultsOnly")) &&
		Text.Contains(TEXT("ToolTip = \"a, b\"")) && Text.Contains(TEXT("/* keep */")) &&
		Text.Contains(TEXT("ClampMin=\"-12\"")) && !Text.Contains(TEXT("Flag")));
	if (!Edit(E::SetValue, TEXT("ToolTip"), TEXT("中文 \"a, b\"\nC:\\temp")) ||
		!Edit(E::SetFlag, TEXT("NoSpinbox")) || !Edit(E::RemoveMetadata, TEXT("ClampMin"))) return false;
	TestTrue(TEXT("Escaped quotes, line breaks and backslashes"), Text.Contains(TEXT("中文 \\\"a, b\\\"\\nC:\\\\temp")));
	TestEqual(TEXT("Keep explicit access"), FClingScriptPropertyEdit::SelectedOption(Text, FClingPropertySpecifiers::EGroup::Edit),
		FString(TEXT("VisibleDefaultsOnly")));
	for (const TCHAR* Bad : {TEXT("None"), TEXT("A,B"), TEXT("Key=0"), TEXT("4Key"), TEXT("BlueprintSetter"), TEXT("FieldNotify")})
	{
		FString Result = TEXT("untouched"), Error;
		TestFalse(Bad, FClingScriptPropertyEdit{E::SetValue, Bad, TEXT("v")}.Apply(Text, Result, Error));
		TestEqual(TEXT("No partial output"), Result, FString(TEXT("untouched")));
	}
	Text = TEXT("UPROPERTY()");
	if (!Edit(E::SetFlag, TEXT("EditConditionHides")) || !Edit(E::SetValue, TEXT("Category"), TEXT("My|Stats")) ||
		!Edit(E::RemoveMetadata, TEXT("EditConditionHides"))) return false;
	TestEqual(TEXT("Clean up last nested entry"), Text, FString(TEXT("UPROPERTY(Category = \"My|Stats\")")));
	if (!Edit(E::RemoveMetadata, TEXT("Category"))) return false;
	TestEqual(TEXT("Restored empty annotation"), Text, FString(TEXT("UPROPERTY()")));
	Text = TEXT("UPROPERTY(meta=(Custom), Transient, meta=(ToolTip=\"x\"))");
	if (!Edit(E::RemoveMetadata, TEXT("ToolTip")) || !Edit(E::DisableSpecifier, TEXT("Transient"))) return false;
	TestEqual(TEXT("Independent metadata lists"), Text, FString(TEXT("UPROPERTY(meta=(Custom))")));
	return true;
}

namespace ClingScriptDetailsTest
{
static TSharedPtr<IPropertyHandle> Find(const TArray<TSharedRef<IDetailTreeNode>>& Nodes, FName Name)
{
	for (const auto& Node : Nodes)
	{
		const auto Handle = Node->CreatePropertyHandle();
		if (Handle && Handle->GetProperty() && Handle->GetProperty()->GetFName() == Name) return Handle;
		TArray<TSharedRef<IDetailTreeNode>> Children;
		Node->GetChildren(Children, true);
		if (const auto Found = Find(Children, Name)) return Found;
	}
	return nullptr;
}

static TSharedPtr<SKismetInspector> OpenDefaults(const TSharedRef<FTabManager>& Tabs)
{
	auto Source = Tabs->TryInvokeTab(ClingScriptBlueprintSourceTabId);
	if (!Source) return nullptr;
	const auto Button = StaticCastSharedPtr<SButton>(ClingViewTest::Find(Source->GetContent(), TEXT("SButton"), TEXT("UECling.OpenClassDefaults")));
	if (!Button || !Button->IsEnabled() || !Button->GetVisibility().IsVisible()) return nullptr;
	Button->SimulateClick();
	auto Tab = Tabs->FindExistingLiveTab(FBlueprintEditorTabs::DefaultEditorID);
	if (!Tab || !Tab->IsForeground() || Tab->GetTabManagerPtr() != Tabs) return nullptr;
	auto Inspector = StaticCastSharedPtr<SKismetInspector>(ClingViewTest::Find(Tab->GetContent(), TEXT("SKismetInspector")));
	if (Inspector) Inspector->Tick(Inspector->GetCachedGeometry(), FSlateApplication::Get().GetCurrentTime(), 0.f);
	return Inspector;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingClassDefaultsTest, "UECling.ScriptBlueprint.ClassDefaults",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingClassDefaultsTest::RunTest(const FString&)
{
	using namespace ClingScriptDetailsTest;
	using E = FClingScriptPropertyEdit::EAction;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Pass -ClingScriptMethodTest to exercise the asset editors, Worker and K2."));
		return true;
	}
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = AActor::StaticClass();
	auto* Actor = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		GetTransientPackage(), FName(*(TEXT("BP_DefaultActor_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(10))),
		RF_Transient | RF_Transactional, nullptr, GWarn));
	if (!Actor || !Editors->OpenEditorForAsset(Actor)) return false;
	{
		ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(Actor); };
		auto* Instance = Editors->FindEditorForAsset(Actor, false);
		if (!Instance || Instance->GetEditorName() != TEXT("ClingActorScriptEditor")) return false;
		auto* Ed = static_cast<FClingActorScriptEditor*>(Instance);
		const auto Inspector = OpenDefaults(Ed->GetTabManager().ToSharedRef());
		if (!TestTrue(TEXT("Actor button foregrounds the existing Kismet defaults inspector"), Inspector &&
			Inspector == Ed->GetDefaultEditor() && Inspector->IsSelected(Actor->GeneratedClass->GetDefaultObject()))) return false;
		const auto Source = Ed->OpenInlineSource();
		FClingScriptDocument::SetDraft(*Actor, Actor->MethodDocument.Replace(TEXT("};"),
			TEXT("    UPROPERTY(EditDefaultsOnly) int32 SpawnCount = 3;\n")
			TEXT("    UPROPERTY(EditAnywhere) int32 UnsetCount;\n};")));
		if (!Source || !Source->CompileDocument()) { AddError(Source ? Source->Status.ToString() : TEXT("No Actor source")); return false; }
		const auto* Count = FindFProperty<FIntProperty>(Actor->GeneratedClass, TEXT("UnsetCount"));
		if (!TestTrue(TEXT("A fresh reflected integer can omit the initializer"), Count &&
			Count->GetPropertyValue_InContainer(Actor->GeneratedClass->GetDefaultObject()) == 0)) return false;
		Inspector->Tick(Inspector->GetCachedGeometry(), FSlateApplication::Get().GetCurrentTime(), 0.f);
		if (!TestTrue(TEXT("Actor defaults follow a new declaration without reopening the tab"),
			FindFProperty<FIntProperty>(Actor->GeneratedClass, TEXT("SpawnCount")) &&
			Inspector->IsSelected(Actor->GeneratedClass->GetDefaultObject()))) return false;
	}

	// A fresh package for a normal automation run. For a cross-process check,
	// mount an isolated directory under Saved instead of writing into Content.
	FString Token;
	const bool bDisk = FParse::Value(FCommandLine::Get(), TEXT("ClingDetailsRoundTrip="), Token);
	FGuid RunId;
	if (bDisk && (!FApp::IsUnattended() || !FGuid::ParseExact(Token, EGuidFormats::Digits, RunId))) return false;
	if (!bDisk) Token = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	// The validator resolves asset domains on a later tick, after unmount.
	// Keep the package in the project's domain throughout that process.
	const FString Mount = TEXT("/Game/UEClingDefaults_") + Token + TEXT("/");
	const FString Folder = FPaths::ProjectSavedDir() / TEXT("Automation/UECling/Defaults") / Token + TEXT("/");
	const FString Name = TEXT("BP_Defaults_") + Token.Left(10);
	const FString Path = Mount + Name;
	if (bDisk)
	{
		IFileManager::Get().MakeDirectory(*Folder, true);
		FPackageName::RegisterMountPoint(Mount, Folder);
	}
	ON_SCOPE_EXIT { if (bDisk) FPackageName::UnRegisterMountPoint(Mount, Folder); };
	const bool bReload = bDisk && FPackageName::DoesPackageExist(Path);
	Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = UActorComponent::StaticClass();
	auto* BP = bReload ? LoadObject<UClingScriptBlueprint>(nullptr, *(Path + TEXT(".") + Name)) :
		Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			bDisk ? CreatePackage(*Path) : GetTransientPackage(), FName(*Name),
			bDisk ? RF_Public | RF_Standalone | RF_Transactional : RF_Transient | RF_Transactional, nullptr, GWarn));
	if (!TestNotNull(TEXT("Component script asset"), BP)) return false;
	if (!bReload)
	{
		FClingScriptDocument::SetDraft(*BP, BP->MethodDocument.Replace(TEXT("};"),
			TEXT("    UPROPERTY(EditAnywhere, BlueprintReadOnly, meta=(ToolTip=\"keep, me\"))\n")
			TEXT("    int32 Score = 7; // tuning\n")
			TEXT("    UPROPERTY(EditAnywhere, BlueprintReadWrite) TArray<int32> Samples{};\n")
			TEXT("    UFUNCTION(BlueprintCallable) int32 ReadScore(int32 Extra) { return Score + Extra; }\n};")));
	}
	if (!Editors->OpenEditorForAsset(BP)) return false;
	ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(BP); };
	auto* Instance = Editors->FindEditorForAsset(BP, false);
	if (!Instance || Instance->GetEditorName() != TEXT("ClingScriptBlueprintEditor")) return false;
	auto* Ed = static_cast<FClingScriptBlueprintEditor*>(Instance);
	auto Tabs = Ed->GetTabManager().ToSharedRef();
	auto Inspector = OpenDefaults(Tabs);
	if (!TestTrue(TEXT("Non-Actor button opens this CDO"), Inspector && Inspector->IsSelected(BP->GeneratedClass->GetDefaultObject()))) return false;
	auto Views = Ed->MethodViews;
	auto Select = [&](bool bPresent = true)
	{
		Views->SwitchTo(SClingScriptViews::EView::Members);
		Views->Selected = TEXT("Score");
		Views->ShowSelection();
		return TestTrue(TEXT("Value widget only for explicit initializers"), Views->VariableDetails.IsValid() &&
			Views->PropertyView.IsValid() == bPresent);
	};
	auto Compile = [&]()
	{
		if (!Views->CompileDocument()) { AddError(Views->Status.ToString()); return false; }
		Inspector->Tick(Inspector->GetCachedGeometry(), FSlateApplication::Get().GetCurrentTime(), 0.f);
		return TestTrue(TEXT("Defaults inspector follows reinstancing"), Inspector->IsSelected(BP->GeneratedClass->GetDefaultObject()));
	};
	auto Score = [&]() -> int32
	{
		const auto* Property = FindFProperty<FIntProperty>(BP->GeneratedClass, TEXT("Score"));
		return Property ? Property->GetPropertyValue_InContainer(BP->GeneratedClass->GetDefaultObject()) : INDEX_NONE;
	};
	auto Verify = [&]()
	{
		auto* CDO = CastChecked<UActorComponent>(BP->GeneratedClass->GetDefaultObject());
		const auto* Array = FindFProperty<FArrayProperty>(BP->GeneratedClass, TEXT("Samples"));
		if (!TestTrue(TEXT("Inherited setting and container default"), CDO->bAutoActivate && Array &&
			FScriptArrayHelper(Array, Array->ContainerPtrToValuePtr<void>(CDO)).Num() == 1)) return false;
		if (!TestEqual(TEXT("Class override wins over unchanged initializer"), Score(), 31)) return false;
		for (auto* Class : {BP->GeneratedClass.Get(), BP->SkeletonGeneratedClass.Get()})
		{
			const auto* Field = FindFProperty<FProperty>(Class, TEXT("Score"));
			const auto* Samples = FindFProperty<FArrayProperty>(Class, TEXT("Samples"));
			if (!TestTrue(TEXT("Array flag reaches both classes"), Samples && Samples->HasMetaData(TEXT("NoElementDuplicate")))) return false;
			if (!TestTrue(TEXT("Published flags and metadata"), Field && Field->GetMetaData(TEXT("ClampMin")) == TEXT("-8") &&
				Field->GetMetaData(TEXT("WheelStep")) == TEXT("2") &&
				Field->GetMetaData(TEXT("DisplayName")) == TEXT("Player Score") && Field->GetMetaData(TEXT("ToolTip")) == TEXT("keep, me") &&
				!Field->HasMetaData(TEXT("NoSpinbox")) && Field->HasAllPropertyFlags(CPF_Edit | CPF_DisableEditOnInstance | CPF_SaveGame))) return false;
		}
		const auto* Fresh = NewObject<UActorComponent>(GetTransientPackage(), BP->GeneratedClass);
		return TestEqual(TEXT("New instance sees the saved default"),
			FindFProperty<FIntProperty>(BP->GeneratedClass, TEXT("Score"))->GetPropertyValue_InContainer(Fresh), 31);
	};
	if (!bReload)
	{
		if (!Select()) return false;
		Views->Selected = TEXT("Samples");
		Views->ShowSelection();
		const auto Previous = Views->VariableDetails.Pin();
		if (!Previous) return false;
		const auto ArrayMenu = Previous->MetadataMenu();
		if (!TestTrue(TEXT("Array menu excludes scalar and struct-only options"),
			ClingViewTest::HasCompletionLabel(ArrayMenu, TEXT("EditFixedOrder")) &&
			ClingViewTest::HasCompletionLabel(ArrayMenu, TEXT("NoElementDuplicate")) &&
			!ClingViewTest::HasCompletionLabel(ArrayMenu, TEXT("TitleProperty")) &&
			!ClingViewTest::HasCompletionLabel(ArrayMenu, TEXT("ClampMin")))) return false;
		Previous->SelectMetadata(TEXT("NoElementDuplicate"), true, {});
		Previous->AddEntry();
		if (!TestTrue(TEXT("Existing array option removed from menu"), BP->MethodDraft.Contains(TEXT("NoElementDuplicate")) &&
			!ClingViewTest::HasCompletionLabel(Previous->MetadataMenu(), TEXT("NoElementDuplicate")))) return false;
		if (!Select() || !TestFalse(TEXT("Inactive variable panel cannot change the new selection"),
			Previous->Apply({E::SetValue, TEXT("ToolTip"), TEXT("stale")}))) return false;
		auto Details = Views->VariableDetails.Pin();
		if (!TestTrue(TEXT("Numeric menu"), ClingViewTest::HasCompletionLabel(Details->MetadataMenu(), TEXT("ClampMin")))) return false;
		Details->SelectMetadata(TEXT("ArrayClamp"), false, {});
		if (!TestTrue(TEXT("Offers a sibling array before compilation"), Details->NewChoices.Contains(TEXT("Samples")) &&
			ClingViewTest::HasCompletionLabel(Details->ValueMenu({}), TEXT("Samples")))) return false;
		Details->SelectMetadata(TEXT("EditCondition"), false, {});
		if (!TestTrue(TEXT("Offers inherited bools without changing the draft"), Details->NewChoices.Contains(TEXT("bAutoActivate")) &&
			!Details->NewChoices.Contains(TEXT("Samples")) && !BP->MethodDraft.Contains(TEXT("EditCondition")))) return false;
		Details->SelectMetadata(TEXT("Units"), false, {});
		if (!TestTrue(TEXT("Offers engine units"), Details->NewChoices.Contains(TEXT("cm")))) return false;
		if (Views->PropertyView->GetPropertyHandle()->SetValue(int32(9)) != FPropertyAccess::Success) return false;
		Details->SelectMetadata(TEXT("ClampMin"), false, {});
		Details->NewValue->SetText(INVTEXT("-8"));
		Details->AddEntry();
		const FString BeforeBadValue = BP->MethodDraft;
		if (!TestFalse(TEXT("Invalid range rejected"), Details->Apply({E::SetValue, TEXT("ClampMax"), TEXT("-10")})) ||
			!TestEqual(TEXT("Bad value leaves draft intact"), BP->MethodDraft, BeforeBadValue)) return false;
		if (!Details->Apply({E::SetValue, TEXT("WheelStep"), TEXT("2")}) ||
			!Details->Apply({E::EnableSpecifier, TEXT("EditDefaultsOnly"), {}}) ||
			!Details->Apply({E::SetValue, TEXT("DisplayName"), TEXT("Player Score")}) ||
			!Details->Apply({E::SetValue, TEXT("NoSpinbox"), TEXT("true")}) ||
			!TestTrue(TEXT("Form writes a draft only and preserves the initializer"), BP->NewVariables.IsEmpty() &&
				BP->MethodDraft.Contains(TEXT("ClampMin = \"-8\"")) && BP->MethodDraft.Contains(TEXT("Score = 9; // tuning")))) return false;
		if (!Compile() || !TestEqual(TEXT("Initial compiled value"), Score(), 9)) return false;
		const FGuid Guid = BP->NewVariables[0].VarGuid;
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
		// 5.8 exposes the selection but only the row generator exposes its tree.
		const auto Rows = FModuleManager::GetModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"))
			.CreatePropertyRowGenerator(FPropertyRowGeneratorArgs());
		Rows->SetObjects({Inspector->GetPropertyView()->GetSelectedObjects()[0].Get()});
		const auto Root = Rows->GetRootTreeNodes();
#else
		const auto Root = Inspector->GetPropertyView()->GetRootTreeNodes();
#endif
		auto Local = Find(Root, TEXT("Score"));
		auto Inherited = Find(Root, TEXT("bAutoActivate"));
		auto List = Find(Root, TEXT("Samples"));
		if (!TestTrue(TEXT("Native class defaults exposes local, inherited and array properties"), Local && Inherited && List && List->AsArray())) return false;
		if (!TestTrue(TEXT("Property editor commits class defaults"), Local->SetValue(31) == FPropertyAccess::Success &&
			Inherited->SetValue(true) == FPropertyAccess::Success && List->AsArray()->AddItem() == FPropertyAccess::Success)) return false;
		if (!Select() || !TestTrue(TEXT("Variable shows the same live default"), Views->VariableDetails.Pin()->ClassValue.IsValid())) return false;
		int32 Value = 0;
		Views->VariableDetails.Pin()->ClassValue.Pin()->GetValue(Value);
		if (!TestEqual(TEXT("Same CDO in both panels"), Value, 31)) return false;
		if (!Views->VariableDetails.Pin()->Apply({E::RemoveMetadata, TEXT("NoSpinbox"), {}})) return false;
		// Rebuild from source and confirm the reverse direction too.
		FClingScriptDocument::SetDraft(*BP, BP->MethodDraft.Replace(TEXT("EditDefaultsOnly"), TEXT("EditDefaultsOnly, SaveGame")));
		Views->OpenDocument();
		if (!Select() || !TestTrue(TEXT("C++ source to Details"), Views->VariableDetails.Pin()->Macro.Contains(TEXT("SaveGame")))) return false;
		if (!Compile() || !Verify() || !TestEqual(TEXT("Same property identity"), BP->NewVariables[0].VarGuid, Guid)) return false;
		FClingScriptDocument::SetDraft(*BP, BP->MethodDocument.Replace(TEXT("Score + Extra"), TEXT("Score + Extra + 1")));
		if (!Compile() || !Verify()) return false;
		FString Screens;
		if (FParse::Value(FCommandLine::Get(), TEXT("ClingDetailsScreenshots="), Screens))
		{
			Views->OpenDocument();
			if (!Select()) return false;
			const auto Window = FSlateApplication::Get().FindWidgetWindow(Views.ToSharedRef());
			if (!Window || !ClingViewTest::Capture(Window.ToSharedRef(), Screens, TEXT("ClassDefaults.png"))) return false;
			auto Picker = StaticCastSharedPtr<SComboButton>(ClingViewTest::Find(Views.ToSharedRef(), TEXT("SComboButton"), TEXT("UECling.AddMetadata")));
			if (!TestTrue(TEXT("Picker rendered in the variable panel"), Picker && Picker->GetCachedGeometry().GetLocalSize().X > 0)) return false;
			Picker->SetIsOpen(true, false);
			ON_SCOPE_EXIT { Picker->SetIsOpen(false); };
			const auto Menu = Picker->GetMenuWindow();
			if (!TestTrue(TEXT("Open metadata picker"), Menu.IsValid())) return false;
			auto& Slate = FSlateApplication::Get();
			Slate.ForceRedrawWindow(Menu.ToSharedRef());
			Slate.ForceRedrawWindow(Menu.ToSharedRef());
			TArray<FColor> Pixels;
			FIntVector Size(0, 0, 0);
			if (!Slate.TakeScreenshot(Menu.ToSharedRef(), Pixels, Size) || Size.X <= 0 || Size.Y <= 0) return false;
			TArray64<uint8> PNG;
			FImageUtils::PNGCompressImageArray(Size.X, Size.Y, Pixels, PNG);
			if (!FFileHelper::SaveArrayToFile(PNG, *(Screens / TEXT("Metadata.png")))) return false;
			TSharedPtr<SWidget> Entry;
			if (!TestTrue(TEXT("Offer ClampMax, omit existing ClampMin"),
				ClingViewTest::HasCompletionLabel(Menu.ToSharedRef(), TEXT("ClampMax"), &Entry) &&
				!ClingViewTest::HasCompletionLabel(Menu.ToSharedRef(), TEXT("ClampMin")))) return false;
			while (Entry && Entry->GetType() != TEXT("SMenuEntryButton")) Entry = Entry->GetParentWidget();
			if (!TestTrue(TEXT("A real metadata menu action"), Entry.IsValid())) return false;
			StaticCastSharedPtr<SButton>(Entry)->SimulateClick();
			// IsEnabled is a cached Slate attribute. Give the owner window
			// a frame after each interaction, just as in the editor.
			Slate.ForceRedrawWindow(Window.ToSharedRef());
			if (!TestTrue(TEXT("ClampMax has been selected"), Views->VariableDetails.IsValid() &&
				Views->VariableDetails.Pin()->NewKey->GetText().ToString() == TEXT("ClampMax"))) return false;
			auto Input = StaticCastSharedPtr<SEditableTextBox>(ClingViewTest::Find(Views.ToSharedRef(), TEXT("SEditableTextBox"), TEXT("UECling.MetadataValue")));
			auto Button = StaticCastSharedPtr<SButton>(ClingViewTest::Find(Views.ToSharedRef(), TEXT("SButton"), TEXT("UECling.CommitMetadata")));
			if (!TestTrue(TEXT("Value box enabled after key selection"), Input && Input->IsEnabled()) ||
				!TestTrue(TEXT("Add button present"), Button.IsValid())) return false;
			Input->SetText(INVTEXT("100"));
			Slate.ForceRedrawWindow(Window.ToSharedRef());
			if (!TestTrue(TEXT("Add enabled after key and value"), Button->IsEnabled())) return false;
			Button->SimulateClick();
			if (!TestTrue(TEXT("Choosing and committing metadata updates the draft only"), BP->MethodDraft.Contains(TEXT("ClampMax = \"100\"")) &&
				!FindFProperty<FProperty>(BP->GeneratedClass, TEXT("Score"))->HasMetaData(TEXT("ClampMax")))) return false;
			Picker->SetIsOpen(false);
			// Also exercise the value dropdown. Source is still a draft, so
			// the current initializer, earlier metadata and CDO must survive.
			if (!Select()) return false;
			const auto Current = Views->VariableDetails.Pin();
			Current->SelectMetadata(TEXT("EditCondition"), false, {});
			Slate.ForceRedrawWindow(Window.ToSharedRef());
			auto Choices = StaticCastSharedPtr<SComboButton>(ClingViewTest::Find(Views.ToSharedRef(), TEXT("SComboButton"), TEXT("UECling.MetadataChoices")));
			if (!TestTrue(TEXT("Value suggestions rendered"), Choices && Choices->GetCachedGeometry().GetLocalSize().X > 0)) return false;
			Choices->SetIsOpen(true, false);
			ON_SCOPE_EXIT { Choices->SetIsOpen(false); };
			const auto Popup = Choices->GetMenuWindow();
			if (!TestTrue(TEXT("Open property choices"), Popup.IsValid())) return false;
			Slate.ForceRedrawWindow(Popup.ToSharedRef());
			Slate.ForceRedrawWindow(Popup.ToSharedRef());
			Entry.Reset();
			if (!TestTrue(TEXT("Offer inherited bAutoActivate"), ClingViewTest::HasCompletionLabel(Popup.ToSharedRef(), TEXT("bAutoActivate"), &Entry))) return false;
			while (Entry && Entry->GetType() != TEXT("SMenuEntryButton")) Entry = Entry->GetParentWidget();
			if (!Entry) return false;
			StaticCastSharedPtr<SButton>(Entry)->SimulateClick();
			if (!ClingViewTest::Capture(Window.ToSharedRef(), Screens, TEXT("EditCondition.png")) ||
				!TestEqual(TEXT("Inherited name fills value"), Current->NewValue->GetText().ToString(), FString(TEXT("bAutoActivate")))) return false;
			Current->AddEntry();
			if (!TestTrue(TEXT("Dependent choices become available without publishing"), BP->MethodDraft.Contains(TEXT("EditCondition = \"bAutoActivate\"")) &&
				BP->MethodDraft.Contains(TEXT("ClampMax = \"100\"")) && Score() == 31 &&
				ClingViewTest::HasCompletionLabel(Current->MetadataMenu(), TEXT("EditConditionHides")))) return false;
			FClingScriptDocument::DiscardDraft(*BP);
		}
		Views->OpenDocument();
		if (!Select()) return false;
		const auto OldValue = Views->PropertyView;
		if (!Screens.IsEmpty())
		{
			const auto Window = FSlateApplication::Get().FindWidgetWindow(Views.ToSharedRef());
			if (!Window || !ClingViewTest::Capture(Window.ToSharedRef(), Screens, TEXT("InitializerOn.png"))) return false;
			auto Toggle = StaticCastSharedPtr<SCheckBox>(ClingViewTest::Find(Views.ToSharedRef(), TEXT("SCheckBox"), TEXT("UECling.UseInitializer")));
			if (!TestTrue(TEXT("Visible initializer checkbox"), Toggle && Toggle->IsChecked() && Toggle->GetCachedGeometry().GetLocalSize().X > 0)) return false;
			Toggle->ToggleCheckedState();
		}
		else if (!Views->VariableDetails.Pin()->SetInitializer(false)) return false;
		OldValue->GetPropertyHandle()->SetValue(int32(42));
		if (!TestTrue(TEXT("Clear removes the assignment and ignores late edits"), !Views->PropertyView &&
			BP->MethodDraft.Contains(TEXT("int32 Score; // tuning")) && BP->MethodDocument.Contains(TEXT("Score = 9;")) && Score() == 31)) return false;
		if (!Compile() || !Verify() || !Select(false)) return false;
		if (!Screens.IsEmpty())
		{
			const auto Window = FSlateApplication::Get().FindWidgetWindow(Views.ToSharedRef());
			if (!Window || !ClingViewTest::Capture(Window.ToSharedRef(), Screens, TEXT("InitializerOff.png"))) return false;
			auto Toggle = StaticCastSharedPtr<SCheckBox>(ClingViewTest::Find(Views.ToSharedRef(), TEXT("SCheckBox"), TEXT("UECling.UseInitializer")));
			if (!TestTrue(TEXT("No implicit zero in the initializer row"), Toggle && !Toggle->IsChecked() &&
				ClingViewTest::HasCompletionLabel(Views.ToSharedRef(), TEXT("Not set")))) return false;
		}
		if (bDisk)
		{
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			const FString File = FPackageName::LongPackageNameToFilename(Path, FPackageName::GetAssetPackageExtension());
			const FString Expected = Folder / (Name + FPackageName::GetAssetPackageExtension());
			if (!TestTrue(*FString::Printf(TEXT("Automation fixture %s maps to %s"), *File, *Expected), FPaths::IsSamePath(File, Expected))) return false;
			if (!TestTrue(TEXT("Save asset defaults"), UPackage::SavePackage(BP->GetOutermost(), BP, *File, Args))) return false;
		}
	}
	else if (!Verify() || !Compile() || !Verify() || !Select(false)) return false;
	if (!TestTrue(TEXT("The compiled declaration still omits the initializer"),
		BP->MethodDocument.Contains(TEXT("int32 Score; // tuning")))) return false;
	UE_LOG(LogTemp, Display, TEXT("SBP-DETAILS roundtrip=%d reload=%d Score=%d inherited=1 samples=1"), bDisk, bReload, Score());
	if (!bDisk)
	{
		const FString Accepted = BP->MethodDocument;
		const auto Revision = BP->MethodRevision;
		FClingScriptDocument::SetDraft(*BP, Accepted.Replace(TEXT("EditDefaultsOnly"), TEXT("EditDefaultsOnly, EditAnywhere")));
		if (!TestFalse(TEXT("Conflicting access never publishes"), Views->CompileDocument()) ||
			!TestTrue(TEXT("A failed draft cannot replace class defaults"), BP->MethodDocument == Accepted && BP->MethodRevision == Revision && Verify())) return false;
		FClingScriptDocument::DiscardDraft(*BP);
		Views->OpenDocument();
		if (!Select(false) || !Views->VariableDetails.Pin()->SetInitializer(true) || !Select() ||
			!TestTrue(TEXT("Opting back in starts with the tuned class default"), BP->MethodDraft.Contains(TEXT("Score = 31;")))) return false;
		if (Views->PropertyView->GetPropertyHandle()->SetValue(int32(0)) != FPropertyAccess::Success ||
			!TestTrue(TEXT("An explicit zero is a draft until compilation"), BP->MethodDraft.Contains(TEXT("Score = 0;")) && Score() == 31) ||
			!Compile() || !TestEqual(TEXT("An explicit zero does replace the CDO value"), Score(), 0)) return false;
		FClingScriptDocument::SetDraft(*BP, BP->MethodDocument.Replace(TEXT("Score = 0"), TEXT("Score = 13")));
		if (!Compile() || !TestEqual(TEXT("Changing the initializer deliberately publishes a new default"), Score(), 13)) return false;
		FClingScriptDocument::SetDraft(*BP, BP->MethodDocument.Replace(TEXT("Score = 13"), TEXT("Score")));
		if (!Compile() || !TestEqual(TEXT("Omission in full source keeps the class default too"), Score(), 13)) return false;
		FClingScriptDocument::SetDraft(*BP, BP->MethodDocument.Replace(TEXT("Score; // tuning"), TEXT("Score{}; // tuning")));
		if (!Compile() || !Select() || !TestEqual(TEXT("Empty braces explicitly initialize"), Score(), 0)) return false;
	}
	return true;
}

#endif
