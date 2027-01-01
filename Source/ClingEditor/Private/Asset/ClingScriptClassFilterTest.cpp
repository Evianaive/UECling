// Copyright 2027 Evianaive
// SPDX-License-Identifier: Apache-2.0

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Asset/ClingScriptClassFilter.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptVariableDetails.h"
#include "Asset/ClingViewTestUtils.h"
#include "Asset/SClingScriptViews.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ClingScriptBlueprint.h"
#include "EditorClassUtils.h"
#include "Engine/DataAsset.h"
#include "Engine/Texture2D.h"
#include "HAL/FileManager.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "PropertyEditorUtils.h"
#include "Rendering/DrawElements.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"
#include "Widgets/Input/SEditableTextBox.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptClassFilterTest, "UECling.ScriptBlueprint.SoftPathFilters",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptClassFilterTest::RunTest(const FString&)
{
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Run unattended with -ClingScriptMethodTest."));
		return true;
	}
	FString Token;
	const bool bDisk = FParse::Value(FCommandLine::Get(), TEXT("ClingSoftFilterRoundTrip="), Token);
	FGuid Id;
	if (bDisk && !FGuid::ParseExact(Token, EGuidFormats::Digits, Id)) return false;
	if (!bDisk) Token = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString Mount = TEXT("/Game/ClingSoftFilters_") + Token + TEXT("/");
	const FString Folder = FPaths::ProjectSavedDir() / TEXT("Automation/UECling/SoftFilters") / Token + TEXT("/");
	if (bDisk)
	{
		IFileManager::Get().MakeDirectory(*Folder, true);
		FPackageName::RegisterMountPoint(Mount, Folder);
	}
	ON_SCOPE_EXIT { if (bDisk) FPackageName::UnRegisterMountPoint(Mount, Folder); };
	const FString ItemName = TEXT("BP_Item_") + Token.Left(10);
	const FString Type = TEXT("U") + ItemName;
	const FString ItemPath = Mount + ItemName + TEXT(".") + ItemName;
	const FString OwnerName = TEXT("BP_Container_") + Token.Left(10);
	const bool bReload = bDisk && FPackageName::DoesPackageExist(Mount + OwnerName);
	auto Open = [&](const FString& Name, UClass* Parent, const FString& Sub = FString()) -> UClingScriptBlueprint*
	{
		const FString Path = Mount + Sub + Name;
		if (bReload) return LoadObject<UClingScriptBlueprint>(nullptr, *(Path + TEXT(".") + Name));
		if (FindPackage(nullptr, *Path) || FPackageName::DoesPackageExist(Path)) return nullptr;
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = Parent;
		auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			CreatePackage(*Path), FName(*Name), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
		if (BP) FAssetRegistryModule::AssetCreated(BP);
		return BP;
	};
	auto Compile = [&](UClingScriptBlueprint& BP, const FString& Text)
	{
		FString Error;
		FClingScriptDocument::SetDraft(BP, Text);
		if (FClingScriptDocument::Compile(BP, Error)) return true;
		AddError(BP.GetName() + TEXT(" ") + Error);
		return false;
	};
	TStrongObjectPtr<UClingScriptBlueprint> Item;
	if (bReload)
	{
		FAssetRegistryModule::GetRegistry().ScanPathsSynchronous({Mount}, true);
		if (!TestTrue(TEXT("Menu includes unloaded SBP"), FClingScriptClassFilter().Choices().Contains(Type)) ||
			!TestNull(TEXT("Menu did not load the SBP"), FindObject<UClingScriptBlueprint>(nullptr,
				*(Mount + ItemName + TEXT(".") + ItemName)))) return false;
	}
	else
	{
		Item.Reset(Open(ItemName, UPrimaryDataAsset::StaticClass()));
		if (!Item || !Compile(*Item, Item->MethodDocument)) return false;
	}
	TStrongObjectPtr<UClingScriptBlueprint> Owner(Open(OwnerName, UObject::StaticClass()));
	if (!Owner) return false;
	if (!bReload)
	{
		const FString Fields = TEXT("UPROPERTY(EditAnywhere) FSoftObjectPath Target;\n")
			TEXT("UPROPERTY(EditAnywhere, meta=(AllowedClasses=\"") + Type + TEXT(", /Script/Engine.Texture2D\")) FSoftObjectPath Mixed;\n")
			TEXT("UPROPERTY(EditAnywhere, meta=(DisallowedClasses=\"") + Type + TEXT("\")) FSoftObjectPath Denied;\n")
			TEXT("UPROPERTY(EditAnywhere, meta=(AllowedClasses=\"") + Item->GeneratedClass->GetPathName() + TEXT("\")) FSoftObjectPath ExplicitPath;\n")
			TEXT("UPROPERTY(EditAnywhere, meta=(MetaClass=\"") + Type + TEXT("\")) FSoftClassPath Kind;\n};");
		if (!Compile(*Owner, Owner->MethodDocument.Replace(TEXT("};"), *Fields))) return false;
		auto Views = SNew(SClingScriptViews, Owner.Get());
		Views->SwitchTo(SClingScriptViews::EView::Members);
		Views->Selected = TEXT("ExplicitPath");
		Views->ShowSelection();
		const FString Before = FClingScriptDocument::Read(*Owner);
		const auto Explicit = Views->VariableDetails.Pin();
		if (!TestTrue(TEXT("Full path displayed as a short name"), Explicit &&
			Explicit->DisplayFilter(Explicit->Metadata.FindRef(TEXT("AllowedClasses"))) == Type)) return false;
		auto Window = SNew(SWindow).ClientSize(FVector2D(1200, 820)).Content()[Views];
		auto& Slate = FSlateApplication::Get();
		Slate.AddWindow(Window, false);
		ON_SCOPE_EXIT { Window->RequestDestroyWindow(); };
		// Details rows are virtualized. Arrange the hidden window twice without
		// rendering it to the desktop, so the list realizes the actual row.
		for (int32 Pass = 0; Pass < 2; ++Pass)
		{
			Window->SlatePrepass();
			FSlateWindowElementList Elements(Window);
			Window->PaintWindow(Slate.GetCurrentTime(), Slate.GetDeltaTime(), Elements, FWidgetStyle(), true);
		}
		const auto Box = StaticCastSharedPtr<SEditableTextBox>(ClingViewTest::Find(Views,
			TEXT("SEditableTextBox"), TEXT("UECling.Metadata.AllowedClasses")));
		if (!TestTrue(TEXT("Metadata row is present"), Box.IsValid()) ||
			!TestEqual(TEXT("Readable metadata in the actual row"), Box->GetText().ToString(), Type)) return false;
		const auto Input = ClingViewTest::Find(Box.ToSharedRef(), TEXT("SEditableText"));
		if (!TestTrue(TEXT("Class filter remains editable"), Input.IsValid())) return false;
		Input->OnFocusLost(FFocusEvent(EFocusCause::Mouse, 0));
		Views->Selected = TEXT("Target");
		Views->ShowSelection();
		if (!TestEqual(TEXT("Viewing and leaving a field preserves explicit class paths"),
			FClingScriptDocument::Read(*Owner), Before)) return false;
		const auto Details = Views->VariableDetails.Pin();
		if (!TestTrue(TEXT("Details for soft path"), Details.IsValid())) return false;
		Details->SelectMetadata(TEXT("AllowedClasses"), false, {});
		if (!TestTrue(TEXT("SBP offered in metadata menu"),
			Details->NewChoices.Contains(Type) && ClingViewTest::HasCompletionLabel(Details->ValueMenu({}), Type))) return false;
		if (!TestEqual(TEXT("Choice inserts package.object, not a class or disk path"),
			Details->ScriptObjectPaths.FindRef(Type), ItemPath)) return false;
		Details->NewValue->SetText(FText::FromString(Details->ScriptObjectPaths.FindRef(Type)));
		Details->AddEntry();
		if (!TestTrue(TEXT("Compile from editor"), Views->CompileDocument())) return false;
	}
	FClingScriptDocument Doc;
	FString Error;
	const FString Source = Owner->MethodDocument;
	if (!FClingScriptDocument::Parse(*Owner, Source, Doc, Error)) { AddError(Error); return false; }
	const auto* Field = Doc.Find(TEXT("Target"));
	if (!TestTrue(TEXT("Asset path in source, no artificial include"), Field &&
		Field->Property.Metadata.FindRef(TEXT("AllowedClasses")) == ItemPath && !Source.Contains(TEXT("ScriptBlueprint/")))) return false;
	if (bReload) Item.Reset(Open(ItemName, UPrimaryDataAsset::StaticClass()));
	if (!Item || !Item->GeneratedClass) return false;
	const UClass* Constraint = Item->GeneratedClass;
	if (!TestTrue(TEXT("Unedited full path survives compile"), Doc.Find(TEXT("ExplicitPath")) &&
		Doc.Find(TEXT("ExplicitPath"))->Property.Metadata.FindRef(TEXT("AllowedClasses")) == Constraint->GetPathName())) return false;
	const auto* Target = FindFProperty<FStructProperty>(Owner->GeneratedClass, TEXT("Target"));
	const auto* Mixed = FindFProperty<FStructProperty>(Owner->GeneratedClass, TEXT("Mixed"));
	const auto* Denied = FindFProperty<FStructProperty>(Owner->GeneratedClass, TEXT("Denied"));
	const auto* Kind = FindFProperty<FStructProperty>(Owner->GeneratedClass, TEXT("Kind"));
	if (!Target || !Mixed || !Denied || !Kind) return false;
	if (!TestEqual(TEXT("Class path on property"), Target->GetMetaData(TEXT("AllowedClasses")), Constraint->GetPathName()) ||
		!TestTrue(TEXT("Class selector resolves generated class"),
			FEditorClassUtils::GetClassFromString(Kind->GetMetaData(TEXT("MetaClass"))) == Constraint)) return false;
	auto Filters = [&](const FProperty& P, const TArray<const UClass*>& Allowed, const TArray<const UClass*>& DeniedList)
	{
		TArray<const UClass*> A, D;
		PropertyEditorUtils::GetAllowedAndDisallowedClasses({Owner->GeneratedClass->GetDefaultObject()}, P, A, D, false);
		return TestTrue(P.GetName() + TEXT(" UE property editor filters"), A == Allowed && D == DeniedList);
	};
	if (!Filters(*Target, {Constraint}, {}) || !Filters(*Mixed, {Constraint, UTexture2D::StaticClass()}, {}) ||
		!Filters(*Denied, {}, {Constraint})) return false;
	auto Reject = [&](const FString& NewName, const FString& Reason)
	{
		FClingScriptDocument Invalid;
		FString Message;
		return TestTrue(Reason, !FClingScriptDocument::Parse(*Owner, Source.Replace(*Type, *NewName), Invalid, Message) &&
			Message.Contains(Reason));
	};
	if (!Reject(Type + TEXT("Missing"), TEXT("Unknown Script Blueprint")) ||
		!Reject(TEXT("../BP_Item.BP_Item"), TEXT("mounted object path")) ||
		!Reject(ItemPath + TEXT("Wrong"), TEXT("Expected the Script Blueprint object path"))) return false;
	if (!bReload)
	{
		if (bDisk)
		{
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			for (auto* BP : {Item.Get(), Owner.Get()})
			{
				const FString File = FPackageName::LongPackageNameToFilename(BP->GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension());
				if (!FPaths::IsSamePath(File, Folder / (BP->GetName() + FPackageName::GetAssetPackageExtension())) ||
					!UPackage::SavePackage(BP->GetOutermost(), BP, *File, Args)) return false;
			}
		}
		TStrongObjectPtr<UClingScriptBlueprint> Other(Open(ItemName, UPrimaryDataAsset::StaticClass(), TEXT("Other/")));
		if (!Other || !Compile(*Other, Other->MethodDocument)) return false;
		const auto Choices = FClingScriptClassFilter().Choices();
		if (!TestTrue(TEXT("Same name choices include folders"), !Choices.Contains(Type) &&
			Choices.Contains(Mount + ItemName) && Choices.Contains(Mount + TEXT("Other/") + ItemName)) ||
			!Reject(Type, TEXT("Ambiguous Script Blueprint"))) return false;
		FClingScriptDocument Qualified;
		const FString OtherPackage = Mount + TEXT("Other/") + ItemName;
		const FString WithPaths = Source.Replace(*Type, *OtherPackage)
			.Replace(*(ItemPath + TEXT("\"")), *(OtherPackage + TEXT(".") + ItemName + TEXT("\"")));
		if (!TestTrue(TEXT("Package identifies the selected duplicate"), FClingScriptDocument::Parse(*Owner,
			WithPaths, Qualified, Error) && Qualified.Find(TEXT("Target")) &&
			Qualified.Find(TEXT("Target"))->Property.ResolvedClassFilters.FindRef(TEXT("AllowedClasses")) == Other->GeneratedClass->GetPathName())) return false;
	}
	UE_LOG(LogTemp, Display, TEXT("SBP-SOFT reload=%d type=%s property=%s UEFilters=pass"), bReload, *Type, *Constraint->GetPathName());
	return true;
}
#endif
