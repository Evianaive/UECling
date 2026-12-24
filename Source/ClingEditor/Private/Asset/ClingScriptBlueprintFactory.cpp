#include "Asset/ClingScriptBlueprintFactory.h"

#include "ClingScriptBlueprint.h"
#include "ClingFileScriptWorkspace.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingTypedScriptSource.h"
#include "Misc/Paths.h"
#include "GameFramework/Actor.h"
#include "ClassViewerFilter.h"
#include "ClassViewerModule.h"
#include "Factories/BlueprintFactory.h"
#include "KismetCompilerModule.h"
#include "UObject/StrongObjectPtr.h"
#include "Kismet2/KismetEditorUtilities.h"

UClingScriptBlueprintFactory::UClingScriptBlueprintFactory()
{
	bCreateNew = true;
	bEditAfterNew = true;
	SupportedClass = UClingScriptBlueprint::StaticClass();
	ParentClass = AActor::StaticClass();
}

bool UClingScriptBlueprintFactory::IsSupportedParent(const UClass* Candidate)
{
	if (!Candidate || !Candidate->HasAnyClassFlags(CLASS_Native) ||
		Candidate->HasAnyClassFlags(CLASS_Deprecated | CLASS_NewerVersionExists | CLASS_Interface | CLASS_Hidden | CLASS_HideDropDown) ||
		!FKismetEditorUtilities::CanCreateBlueprintOfClass(Candidate)) return false;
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
	if (FApp::IsUnattended()) return IsSupportedParent(ParentClass.Get());
	struct FParentFilter final : IClassViewerFilter
	{
		virtual bool IsClassAllowed(const FClassViewerInitializationOptions&, const UClass* Candidate,
			TSharedRef<FClassViewerFilterFuncs>) override
		{
			return UClingScriptBlueprintFactory::IsSupportedParent(Candidate);
		}
		virtual bool IsUnloadedClassAllowed(const FClassViewerInitializationOptions&, const TSharedRef<const IUnloadedBlueprintData>,
			TSharedRef<FClassViewerFilterFuncs>) override { return false; }
	};
	TStrongObjectPtr<UBlueprintFactory> Picker(NewObject<UBlueprintFactory>());
	Picker->OnConfigurePropertiesDelegate.BindLambda([](FClassViewerInitializationOptions* Options)
	{
		Options->bShowUnloadedBlueprints = false;
		Options->bEnableClassDynamicLoading = false;
		Options->ClassFilters.Add(MakeShared<FParentFilter>());
	});
	if (!Picker->ConfigureProperties() || !IsSupportedParent(Picker->ParentClass.Get())) return false;
	ParentClass = Picker->ParentClass;
	return true;
}

UObject* UClingScriptBlueprintFactory::FactoryCreateNew(UClass* InClass, UObject* InParent, FName InName, EObjectFlags Flags, UObject* Context, FFeedbackContext* Warn)
{
	if (!IsSupportedParent(ParentClass.Get()))
	{
		if (Warn) Warn->Logf(ELogVerbosity::Error, TEXT("Unsupported Script Blueprint parent %s. Choose a native Blueprint base class."), *GetNameSafe(ParentClass.Get()));
		return nullptr;
	}
	// A temporary session class cannot be resolved by the packaged native module.
	// Bind only the canonical class and the header recorded by the file compiler.
	FString NativeHeader;
	const auto& Reflected = ClingFileScripts::GetLatestReflection();
	const FString ParentPath = ParentClass->GetPathName();
	const auto* Entry = Reflected.Classes.FindByPredicate([&](const auto& Item) { return Item.ClassPath == ParentPath; });
	if (Entry || ParentClass->GetOutermost()->GetFName() == ClingFileScripts::GetStartupPackage() ||
		(!Reflected.SessionPackage.IsEmpty() && ParentClass->GetOutermost()->GetName() == Reflected.SessionPackage))
	{
		if (!Entry || ClingFileScripts::FindLatestClass(ParentPath) != ParentClass.Get() ||
			!ClingTypedScriptAssets::MakeProjectRelativeSourcePath(Entry->SourceFile, FPaths::ProjectDir(), NativeHeader) ||
			!NativeHeader.StartsWith(ClingFileScripts::SourceDirectory() + TEXT("/")) || !NativeHeader.EndsWith(TEXT(".h")) ||
			!FPaths::FileExists(FPaths::ProjectDir() / NativeHeader))
		{
			if (Warn) Warn->Logf(ELogVerbosity::Error, TEXT("Build the canonical script parent and its header under %s before creating a configuration child: %s"), *ClingFileScripts::SourceDirectory(), *ParentPath);
			return nullptr;
		}
	}
	UBlueprint* Created = FKismetEditorUtilities::CreateBlueprint(
		ParentClass.Get(),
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
