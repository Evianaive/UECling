#include "Asset/ClingScriptBlueprintFactory.h"

#include "ClingScriptBlueprint.h"
#include "ClingFileScriptWorkspace.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingTypedScriptSource.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Blueprint/BlueprintSupport.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "GameFramework/Actor.h"
#include "ClassViewerFilter.h"
#include "ClassViewerModule.h"
#include "Factories/BlueprintFactory.h"
#include "KismetCompilerModule.h"
#include "UObject/StrongObjectPtr.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Kismet2/SClassPickerDialog.h"
#include "Misc/MessageDialog.h"
#include "Components/ActorComponent.h"

UClingScriptBlueprintFactory::UClingScriptBlueprintFactory()
{
	bCreateNew = true;
	bEditAfterNew = true;
	SupportedClass = UClingScriptBlueprint::StaticClass();
	ParentClass = AActor::StaticClass();
}

UClingScriptBlueprintFactory* UClingScriptBlueprintFactory::ForInlineDocument()
{
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->Creation = ECreation::InlineDocument;
	return Factory;
}

UClingScriptBlueprintFactory* UClingScriptBlueprintFactory::ForNativeSubclass(UClass* Base)
{
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->Creation = ECreation::NativeSubclass;
	Factory->ParentClass = Base;
	return Factory;
}

UClingScriptBlueprint* UClingScriptBlueprintFactory::InlineParent(const UClass* Candidate)
{
	const auto* Class = Cast<UClingScriptBlueprintGeneratedClass>(Candidate);
	auto* BP = Class ? Cast<UClingScriptBlueprint>(Class->ClassGeneratedBy) : nullptr;
	return BP && BP->bNativeMethod && BP->NativeScriptHeader.IsEmpty() && !BP->MethodDocument.IsEmpty() &&
		BP->GeneratedClass.Get() == Class && BP->ParentClass && Class->GetSuperClass() == BP->ParentClass ? BP : nullptr;
}

bool UClingScriptBlueprintFactory::IsScriptParentAsset(const FAssetData& Data)
{
	if (Data.AssetClassPath != UClingScriptBlueprint::StaticClass()->GetClassPathName()) return false;
	// A missing tag is an older asset. Check again after the picker loads it.
	bool bInline = false;
	return !Data.GetTagValue(TEXT("ClingInlineParent"), bInline) || bInline;
}

namespace
{
	// Class Viewer cannot determine a specialized generated class using IsA()
	// on an unloaded asset. Index only the script assets, once per picker.
	struct FClingParentCandidates
	{
		TSet<FTopLevelAssetPath> Classes;
		FClingParentCandidates()
		{
			TArray<FAssetData> Assets;
			FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get()
				.GetAssetsByClass(UClingScriptBlueprint::StaticClass()->GetClassPathName(), Assets);
			for (const auto& Data : Assets)
			{
				if (!UClingScriptBlueprintFactory::IsScriptParentAsset(Data)) continue;
				FString Path;
				if (Data.GetTagValue(FBlueprintTags::GeneratedClassPath, Path))
					Classes.Add(FSoftObjectPath(FPackageName::ExportTextPathToObjectPath(Path)).GetAssetPath());
			}
		}
		bool Allows(const IUnloadedBlueprintData& Data, const UClingScriptBlueprint* Asset = nullptr) const
		{
			const FTopLevelAssetPath Path = Data.GetClassPathName();
			if (!Classes.Contains(Path) ||
				Data.HasAnyClassFlags(CLASS_Deprecated | CLASS_NewerVersionExists | CLASS_Interface | CLASS_Hidden | CLASS_HideDropDown))
				return false;
			if (!Asset) return true;
			return Asset->bNativeMethod && Asset->GeneratedClass && Asset->ParentClass &&
				Path != Asset->ParentClass->GetClassPathName() && Path != Asset->GeneratedClass->GetClassPathName() &&
				!Data.IsChildOf(Asset->GeneratedClass) &&
				Data.IsChildOf(AActor::StaticClass()) == Asset->ParentClass->IsChildOf<AActor>() &&
				Data.IsChildOf(UActorComponent::StaticClass()) == Asset->ParentClass->IsChildOf<UActorComponent>();
		}
	};
}

bool UClingScriptBlueprintFactory::IsSupportedParent(const UClass* Candidate)
{
	if (!IsValid(Candidate) ||
		Candidate->HasAnyClassFlags(CLASS_Deprecated | CLASS_NewerVersionExists | CLASS_Interface | CLASS_Hidden | CLASS_HideDropDown) ||
		!FKismetEditorUtilities::CanCreateBlueprintOfClass(Candidate)) return false;
	if (!Candidate->HasAnyClassFlags(CLASS_Native))
	{
		const auto* BP = InlineParent(Candidate);
		return BP && BP->Status != BS_Error && !BP->bBeingCompiled;
	}
	// A widget, animation, or other specialized Blueprint needs its own
	// factory and generated class. Never discard those requirements.
	UClass* BlueprintType = nullptr;
	UClass* GeneratedType = nullptr;
	FModuleManager::LoadModuleChecked<IKismetCompilerInterface>(TEXT("KismetCompiler"))
		.GetBlueprintTypesForClass(const_cast<UClass*>(Candidate), BlueprintType, GeneratedType);
	return BlueprintType == UBlueprint::StaticClass() && GeneratedType == UBlueprintGeneratedClass::StaticClass();
}

bool UClingScriptBlueprintFactory::ConfigureProperties()
{
	if (FApp::IsUnattended() || Creation == ECreation::NativeSubclass) return IsSupportedParent(ParentClass.Get());
	struct FParentFilter final : IClassViewerFilter
	{
		FClingParentCandidates Candidates;
		virtual bool IsClassAllowed(const FClassViewerInitializationOptions&, const UClass* Candidate,
			TSharedRef<FClassViewerFilterFuncs>) override
		{
			return UClingScriptBlueprintFactory::IsSupportedParent(Candidate);
		}
		virtual bool IsUnloadedClassAllowed(const FClassViewerInitializationOptions&, const TSharedRef<const IUnloadedBlueprintData> Data,
			TSharedRef<FClassViewerFilterFuncs>) override { return Candidates.Allows(*Data); }
	};
	TStrongObjectPtr<UBlueprintFactory> Picker(NewObject<UBlueprintFactory>());
	Picker->OnConfigurePropertiesDelegate.BindLambda([](FClassViewerInitializationOptions* Options)
	{
		Options->bShowUnloadedBlueprints = true;
		Options->bEnableClassDynamicLoading = true;
		Options->ClassFilters.Add(MakeShared<FParentFilter>());
	});
	if (!Picker->ConfigureProperties() || !IsSupportedParent(Picker->ParentClass.Get())) return false;
	ParentClass = Picker->ParentClass;
	return true;
}

UClass* UClingScriptBlueprintFactory::PickNewParent(UClingScriptBlueprint& Asset)
{
	if (!Asset.ParentClass || FApp::IsUnattended()) return nullptr;
	struct FReparentFilter final : IClassViewerFilter
	{
		FClingParentCandidates Candidates;
		TWeakObjectPtr<UClingScriptBlueprint> Blueprint;
		virtual bool IsClassAllowed(const FClassViewerInitializationOptions&, const UClass* Candidate,
			TSharedRef<FClassViewerFilterFuncs>) override
		{
			UClingScriptBlueprint* BP = Blueprint.Get();
			if (!BP || !BP->ParentClass || !Candidate || Candidate == BP->ParentClass ||
				!BP->GeneratedClass || Candidate->IsChildOf(BP->GeneratedClass) ||
				FCString::Strcmp(BP->ParentClass->GetPrefixCPP(), Candidate->GetPrefixCPP()) ||
				BP->ParentClass->IsChildOf<UActorComponent>() != Candidate->IsChildOf<UActorComponent>() ||
				!UClingScriptBlueprintFactory::IsSupportedParent(Candidate)) return false;
			FString Header;
			return UClingScriptBlueprintFactory::ResolveNativeHeader(*Candidate, Header) && BP->bNativeMethod == Header.IsEmpty();
		}
		virtual bool IsUnloadedClassAllowed(const FClassViewerInitializationOptions&, const TSharedRef<const IUnloadedBlueprintData> Data,
			TSharedRef<FClassViewerFilterFuncs>) override { return Blueprint.IsValid() && Candidates.Allows(*Data, Blueprint.Get()); }
	};
	FClassViewerInitializationOptions Options;
	Options.Mode = EClassViewerMode::ClassPicker;
	// UE's common-class shortcuts bypass the per-picker filter.
	Options.bShowDefaultClasses = false;
	Options.bShowObjectRootClass = Asset.ParentClass && !Asset.ParentClass->IsChildOf<AActor>() &&
		!Asset.ParentClass->IsChildOf<UActorComponent>() && Asset.bNativeMethod;
	Options.bIsBlueprintBaseOnly = true;
	Options.bShowUnloadedBlueprints = Asset.bNativeMethod;
	Options.bEnableClassDynamicLoading = Asset.bNativeMethod;
	auto Filter = MakeShared<FReparentFilter>();
	Filter->Blueprint = &Asset;
	Options.ClassFilters.Add(Filter);
	UClass* Selected = nullptr;
	if (!SClassPickerDialog::PickClass(INVTEXT("Reparent Script Blueprint"), Options, Selected, Asset.GetClass()) ||
		!IsValid(Selected) || !Asset.ParentClass || Selected == Asset.ParentClass) return nullptr;
	const FText Prompt = FText::Format(INVTEXT("Change the parent of {0} from {1} to {2}?\nUE will recompile this Blueprint now. Inherited defaults and components that only exist on the old parent may be lost."),
		FText::FromString(Asset.GetName()), Asset.ParentClass->GetDisplayNameText(), Selected->GetDisplayNameText());
	return FMessageDialog::Open(EAppMsgType::YesNo, EAppReturnType::No, Prompt) == EAppReturnType::Yes ? Selected : nullptr;
}

bool UClingScriptBlueprintFactory::ResolveNativeHeader(const UClass& Parent, FString& NativeHeader)
{
	// A temporary session class cannot be resolved by the packaged native module.
	// Bind only the canonical class and the header recorded by the file compiler.
	NativeHeader.Reset();
	const auto& Reflected = ClingFileScripts::GetLatestReflection();
	const FString ParentPath = Parent.GetPathName();
	const auto* Entry = Reflected.Classes.FindByPredicate([&](const auto& Item) { return Item.ClassPath == ParentPath; });
	if (Entry || Parent.GetOutermost()->GetFName() == ClingFileScripts::GetStartupPackage() ||
		(!Reflected.SessionPackage.IsEmpty() && Parent.GetOutermost()->GetName() == Reflected.SessionPackage))
	{
		if (!Entry || ClingFileScripts::FindLatestClass(ParentPath) != &Parent ||
			!ClingTypedScriptAssets::MakeProjectRelativeSourcePath(Entry->SourceFile, FPaths::ProjectDir(), NativeHeader) ||
			!NativeHeader.StartsWith(ClingFileScripts::SourceDirectory() + TEXT("/")) || !NativeHeader.EndsWith(TEXT(".h")) ||
			!FPaths::FileExists(FPaths::ProjectDir() / NativeHeader))
			return false;
	}
	return true;
}

UObject* UClingScriptBlueprintFactory::FactoryCreateNew(UClass* InClass, UObject* InParent, FName InName, EObjectFlags Flags, UObject* Context, FFeedbackContext* Warn)
{
	if (!IsSupportedParent(ParentClass.Get()))
	{
		if (Warn) Warn->Logf(ELogVerbosity::Error, TEXT("Unsupported Script Blueprint parent %s. Choose a native Blueprint base or a compiled inline Script Blueprint."), *GetNameSafe(ParentClass.Get()));
		return nullptr;
	}
	FString NativeHeader;
	if (!ResolveNativeHeader(*ParentClass.Get(), NativeHeader))
	{
		if (Warn) Warn->Logf(ELogVerbosity::Error, TEXT("Build the canonical script parent and its header under %s before creating a configuration child: %s"), *ClingFileScripts::SourceDirectory(), *ParentClass->GetPathName());
		return nullptr;
	}
	UClass* BlueprintParent = ParentClass.Get();
	if (Creation == ECreation::NativeSubclass && (NativeHeader.IsEmpty() || !BlueprintParent->HasAnyClassFlags(CLASS_Native)))
	{
		if (Warn) Warn->Logf(ELogVerbosity::Error, TEXT("Select a registered C++ script class to derive a new class."));
		return nullptr;
	}
	if (Creation == ECreation::NativeSubclass ||
		(Creation == ECreation::Automatic && NativeHeader.IsEmpty() && !InlineParent(BlueprintParent)))
	{
		FText Error;
		BlueprintParent = CreateNativeParent(*BlueprintParent, InName, NativeHeader, Error);
		if (!BlueprintParent)
		{
			if (Warn) Warn->Logf(ELogVerbosity::Error, TEXT("Script Blueprint: %s"), *Error.ToString());
			if (!FApp::IsUnattended()) FMessageDialog::Open(EAppMsgType::Ok, Error);
			return nullptr;
		}
	}
	UBlueprint* Created = FKismetEditorUtilities::CreateBlueprint(
		BlueprintParent,
		InParent,
		InName,
		BPTYPE_Normal,
		UClingScriptBlueprint::StaticClass(),
		UClingScriptBlueprintGeneratedClass::StaticClass(),
		TEXT("UClingScriptBlueprintFactory"));

	if (UClingScriptBlueprint* ClingBP = Cast<UClingScriptBlueprint>(Created))
	{
		if (!NativeHeader.IsEmpty())
		{
			ClingBP->NativeScriptHeader = MoveTemp(NativeHeader);
			return ClingBP;
		}
		ClingBP->bNativeMethod = true;
		ClingBP->MethodDocument = FClingScriptDocument::EmptyClass(*ClingBP);
		ClingBP->MethodRevision = FGuid::NewGuid();
		return ClingBP;
	}

	return Created;
}
