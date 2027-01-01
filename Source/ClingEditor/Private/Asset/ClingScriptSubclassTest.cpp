// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptCatalog.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/SClingScriptViews.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ClingScriptBlueprint.h"
#include "EdGraphSchema_K2.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "ISinglePropertyView.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "PropertyEditorModule.h"
#include "PropertyHandle.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"
#include "Widgets/Input/SEditableTextBox.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptSubclassTest, "UECling.ScriptBlueprint.Subclass",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptSubclassTest::RunTest(const FString&)
{
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Run unattended with -ClingScriptMethodTest."));
		return true;
	}
	// An optional second editor process reads the first process's test assets.
	FString Token;
	const bool bDisk = FParse::Value(FCommandLine::Get(), TEXT("ClingSubclassRoundTrip="), Token);
	FGuid Id;
	if (bDisk && !FGuid::ParseExact(Token, EGuidFormats::Digits, Id)) return false;
	if (!bDisk) Token = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString Mount = TEXT("/Game/ClingSubclass_") + Token + TEXT("/");
	const FString Folder = FPaths::ProjectSavedDir() / TEXT("Automation/UECling/Subclass") / Token + TEXT("/");
	if (bDisk)
	{
		IFileManager::Get().MakeDirectory(*Folder, true);
		FPackageName::RegisterMountPoint(Mount, Folder);
	}
	ON_SCOPE_EXIT { if (bDisk) FPackageName::UnRegisterMountPoint(Mount, Folder); };
	const FString BaseName = TEXT("BP_Item_") + Token.Left(10);
	const FString ChildName = TEXT("BP_Potion_") + Token.Left(10);
	const FString PickupName = TEXT("BP_Pickup_") + Token.Left(10);
	const FString OwnerName = TEXT("BP_Inventory_") + Token.Left(10);
	const bool bReload = bDisk && FPackageName::DoesPackageExist(Mount + OwnerName);
	auto Open = [&](const FString& Name, UClass* Parent) -> UClingScriptBlueprint*
	{
		const FString Path = Mount + Name;
		if (bReload) return LoadObject<UClingScriptBlueprint>(nullptr, *(Path + TEXT(".") + Name));
		if (FindPackage(nullptr, *Path) || FPackageName::DoesPackageExist(Path)) return nullptr;
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = Parent;
		auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			CreatePackage(*Path), FName(*Name), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
		if (BP) FAssetRegistryModule::AssetCreated(BP);
		return BP;
	};
	auto Compile = [&](UClingScriptBlueprint& Asset, const FString& Source)
	{
		FString Error;
		FClingScriptDocument::SetDraft(Asset, Source);
		if (FClingScriptDocument::Compile(Asset, Error)) return true;
		AddError(Asset.GetName() + TEXT(" ") + Error);
		return false;
	};
	// Load the referring asset first. Its dependencies should survive on disk.
	TStrongObjectPtr<UClingScriptBlueprint> Owner(Open(OwnerName, UObject::StaticClass()));
	TStrongObjectPtr<UClingScriptBlueprint> Base(Open(BaseName, UObject::StaticClass()));
	if (!Owner || !Base || (!bReload && !Compile(*Base, Base->MethodDocument.Replace(
		TEXT("UCLASS()"), TEXT("UCLASS(Blueprintable)"))))) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Open(ChildName, Base->GeneratedClass));
	TStrongObjectPtr<UClingScriptBlueprint> Pickup(Open(PickupName, AActor::StaticClass()));
	const FString Type = TEXT("U") + BaseName;
	if (!Child || !Pickup || (!bReload && !Compile(*Pickup, Pickup->MethodDocument))) return false;
	if (!bReload)
	{
		const FString Fields = TEXT("UPROPERTY(EditDefaultsOnly) TSubclassOf<") + Type + TEXT("> ParentChoice;\n"
			"UPROPERTY(EditDefaultsOnly) TSubclassOf<U") + ChildName + TEXT("> SameKind;\n};");
		if (!Compile(*Child, Child->MethodDocument.Replace(TEXT("};"), *Fields))) return false;
	}
	const auto* ParentChoice = FindFProperty<FClassProperty>(Child->GeneratedClass, TEXT("ParentChoice"));
	const auto* SameKind = FindFProperty<FClassProperty>(Child->GeneratedClass, TEXT("SameKind"));
	if (!TestTrue(TEXT("A script and its direct parent are visible without self-importing"),
		ParentChoice && ParentChoice->MetaClass == Base->GeneratedClass &&
		SameKind && SameKind->MetaClass == Child->GeneratedClass)) return false;
	const FString Header = TEXT("ScriptBlueprint") + Mount + BaseName + TEXT(".h");
	const FName FieldName(TEXT("ItemClass"));
	if (!bReload)
	{
		const FString Before = Owner->MethodDocument;
		{
			auto Views = SNew(SClingScriptViews, Owner.Get());
			Views->SwitchTo(SClingScriptViews::EView::Members);
			Views->BeginAdd(SClingScriptViews::Variables);
			if (!Views->NewName) return false;
			Views->NewName->SetText(INVTEXT("ItemClass"));
			Views->FieldType->Type = TEXT("TSubclassOf<") + Type + TEXT(">");
			if (!TestTrue(TEXT("Unimported script choices are offered only with automatic includes"),
				Views->Catalog.ClassReferences(Views->Doc, true).Contains(Views->FieldType->Type) &&
				!Views->Catalog.ClassReferences(Views->Doc, false).Contains(Views->FieldType->Type))) return false;
			Views->bAutoInclude = false;
			Views->AddMember();
			if (!TestTrue(TEXT("Manual mode does not invent an import"), Views->bError && !Owner->bHasMethodDraft)) return false;
			Views->bAutoInclude = true;
			Views->AddMember();
			if (!TestTrue(TEXT("Adding a variable inserts its logical include before parsing"),
				Views->Selected == TEXT("ItemClass") && Owner->MethodDraft.Contains(Header) &&
				Views->Doc.Find(TEXT("ItemClass")) && Owner->NewVariables.IsEmpty() &&
				Views->Catalog.ClassReferences(Views->Doc, false).Contains(Views->FieldType->Type))) return false;
		}
		FClingScriptDocument::DiscardDraft(*Owner);
		const FString After = Before.Replace(TEXT("};"), *(TEXT(
			"UPROPERTY(EditDefaultsOnly, BlueprintReadWrite)\nTSubclassOf<") + Type + TEXT("> ItemClass;\n"
			"UPROPERTY(EditAnywhere) TSubclassOf<class AActor> ActorClass = nullptr;\n"
			"UPROPERTY(EditDefaultsOnly) TSubclassOf<class A") + PickupName + TEXT("> PickupClass;\n"
			"UPROPERTY(EditAnywhere) TArray<TSubclassOf<") + Type + TEXT(">> Choices;\n"
			"UPROPERTY(EditAnywhere) TMap<FName, TSubclassOf<class ") + Type + TEXT(">> Recipes;\n"
			"UFUNCTION(BlueprintCallable) int32 Evaluate(int32 Value) { return ActorClass.Get() && "
			"PickupClass.Get() == ActorClass.Get() && ItemClass.Get() && "
			"ItemClass.GetDefaultObject()->GetClass() == ItemClass.Get() ? Value + 1 : -1; }\n};")));
		FClingScriptCatalog Catalog;
		Catalog.Refresh(*Owner, true);
		const auto Edit = Catalog.Includes(Before, After);
		if (!TestTrue(TEXT("A template argument alone requests the logical SBP include"),
			Edit.Insert.Contains(Header) && Edit.Insert.Contains(Mount + PickupName + TEXT(".h")) &&
			!Edit.Insert.Contains(TEXT("EditorDocuments")))) return false;
		FClingScriptDocument Doc;
		FString Error;
		TestFalse(TEXT("An unimported loaded asset is never guessed by short name"),
			FClingScriptDocument::Parse(*Owner, After, Doc, Error));
		TestTrue(TEXT("Suggested fix identifies an SBP include"), Error.Contains(TEXT("ScriptBlueprint/")));
		const FString Source = Edit.Insert + After;
		if (!TestTrue(TEXT("Explicit native and script class references parse"),
			FClingScriptDocument::Parse(*Owner, Source, Doc, Error))) { AddError(Error); return false; }
		const auto* Item = Doc.Find(TEXT("ItemClass"));
		if (!TestTrue(TEXT("The draft class selector has the exact base class"), Item &&
			Item->FieldPin.PinCategory == UEdGraphSchema_K2::PC_Class &&
			Item->FieldPin.PinSubCategoryObject.Get() == Base->GeneratedClass.Get() && Item->FieldPin.bIsUObjectWrapper)) return false;
		if (!Compile(*Owner, Source)) return false;
	}
	auto Check = [&]()
	{
		auto* Class = Owner->GeneratedClass.Get();
		const auto* Item = FindFProperty<FClassProperty>(Class, FieldName);
		const auto* Actor = FindFProperty<FClassProperty>(Class, TEXT("ActorClass"));
		const auto* Specific = FindFProperty<FClassProperty>(Class, TEXT("PickupClass"));
		const auto* Choices = FindFProperty<FArrayProperty>(Class, TEXT("Choices"));
		const auto* Inner = Choices ? CastField<FClassProperty>(Choices->Inner) : nullptr;
		const auto* Recipes = FindFProperty<FMapProperty>(Class, TEXT("Recipes"));
		const auto* Value = Recipes ? CastField<FClassProperty>(Recipes->ValueProp) : nullptr;
		return TestTrue(TEXT("Class filters survive K2, including array elements"),
			Item && Item->MetaClass == Base->GeneratedClass && Item->HasAllPropertyFlags(CPF_Edit | CPF_DisableEditOnInstance | CPF_BlueprintVisible) &&
			Actor && Actor->MetaClass == AActor::StaticClass() && Specific && Specific->MetaClass == Pickup->GeneratedClass &&
			Specific->MetaClass->IsChildOf(Actor->MetaClass) && Inner && Inner->MetaClass == Base->GeneratedClass &&
			Value && Value->MetaClass == Base->GeneratedClass && Child->GeneratedClass->IsChildOf(Item->MetaClass) &&
			!AActor::StaticClass()->IsChildOf(Item->MetaClass));
	};
	if (!Check()) return false;
	if (!bReload)
	{
		auto& Properties = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
		auto Assign = [&](FName Field, UObject* Value)
		{
			auto Row = Properties.CreateSingleProperty(Owner->GeneratedClass->GetDefaultObject(), Field, FSinglePropertyParams());
			auto Handle = Row ? Row->GetPropertyHandle() : nullptr;
			return Handle && Handle->SetValue(Value) == FPropertyAccess::Success;
		};
		if (!TestTrue(TEXT("Property editor can assign a derived SBP as the default"),
			Assign(FieldName, Child->GeneratedClass.Get()))) return false;
		if (!TestTrue(TEXT("Native and script actor constraints can both select the same script class"),
			Assign(TEXT("ActorClass"), Pickup->GeneratedClass.Get()) &&
			Assign(TEXT("PickupClass"), Pickup->GeneratedClass.Get()))) return false;
	}
	auto Verify = [&](int32 Expected)
	{
		auto* Class = Owner->GeneratedClass.Get();
		auto* Property = FindFProperty<FClassProperty>(Class, FieldName);
		const auto* Actor = FindFProperty<FClassProperty>(Class, TEXT("ActorClass"));
		const auto* Specific = FindFProperty<FClassProperty>(Class, TEXT("PickupClass"));
		const auto* Defaults = Class->GetDefaultObject();
		if (!TestTrue(TEXT("Class Defaults keeps the derived selection"), Property &&
			Property->GetObjectPropertyValue_InContainer(Defaults) == Child->GeneratedClass &&
			Actor && Actor->GetObjectPropertyValue_InContainer(Defaults) == Pickup->GeneratedClass &&
			Specific && Specific->GetObjectPropertyValue_InContainer(Defaults) == Pickup->GeneratedClass)) return false;
		TStrongObjectPtr<UObject> Instance(NewObject<UObject>(GetTransientPackage(), Class));
		int32 Out = 0;
		return TestTrue(TEXT("A fresh instance reads the selected class via TSubclassOf::Get and GetDefaultObject"),
			Property->GetObjectPropertyValue_InContainer(Instance.Get()) == Child->GeneratedClass &&
			Owner->InvokeMethod(Instance.Get(), 40, Out) && Out == Expected);
	};
	if (bReload)
	{
		FString Error;
		if (!Owner->HasCompiledMethod() && !FClingScriptDocument::RestoreAccepted(*Owner, Error)) { AddError(Error); return false; }
	}
	if (!Verify(bReload ? 42 : 41)) return false;
	if (!bReload)
	{
		const auto Guid = Owner->NewVariables[0].VarGuid;
		if (!Compile(*Owner, Owner->MethodDocument.Replace(TEXT("Value + 1"), TEXT("Value + 2"))) ||
			!TestEqual(TEXT("Method edit preserves variable identity"), Owner->NewVariables[0].VarGuid, Guid) ||
			!Check() || !Verify(42)) return false;
		// A third asset imports the inventory, not the inventory's own includes.
		TStrongObjectPtr<UClingScriptBlueprint> Consumer(Open(TEXT("BP_Shop_") + Token.Left(10), UObject::StaticClass()));
		if (!Consumer) return false;
		const FString ConsumerSource = TEXT("#include \"ScriptBlueprint") + Mount + OwnerName + TEXT(".h\"\n") +
			Consumer->MethodDocument.Replace(TEXT("};"), *(TEXT("UFUNCTION(BlueprintCallable)\nint32 Evaluate(int32 Value) { ")
			TEXT("auto* Inventory = NewObject<U") + OwnerName + TEXT(">(); return Inventory->ItemClass.Get() ? Value + 2 : -1; }\n};")));
		if (!Compile(*Consumer, ConsumerSource)) return false;
		TStrongObjectPtr<UObject> Shop(NewObject<UObject>(GetTransientPackage(), Consumer->GeneratedClass));
		int32 Total = 0;
		if (!TestTrue(TEXT("A transitive class constraint is usable without a duplicate include"),
			Consumer->InvokeMethod(Shop.Get(), 40, Total) && Total == 42)) return false;
		if (bDisk)
		{
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			for (auto* BP : {Base.Get(), Child.Get(), Pickup.Get(), Owner.Get()})
			{
				const FString File = FPackageName::LongPackageNameToFilename(BP->GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension());
				if (!FPaths::IsSamePath(File, Folder / (BP->GetName() + FPackageName::GetAssetPackageExtension())) ||
					!UPackage::SavePackage(BP->GetOutermost(), BP, *File, Args)) return false;
			}
		}
	}
	UE_LOG(LogTemp, Display, TEXT("SBP-SUBCLASS reload=%d constraint=%s value=%s actor=%s result=42"),
		bReload, *Base->GeneratedClass->GetPathName(), *Child->GeneratedClass->GetPathName(), *Pickup->GeneratedClass->GetPathName());
	return true;
}
#endif
