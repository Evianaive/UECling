#include "ClingEditor.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptBlueprintDependencies.h"
#include "ClingScriptClassBrowser.h"
#include "ClingScriptWorkspaceMenu.h"

#include "ClingRuntime.h"
#include "CppHighLight/CodeEditorStyle.h"
#include "ClingEditor/Public/ClingCommandExecutor.h"
#include "Customization/CodeStringCustomization.h"
#include "Customization/ClingFunctionSignatureCustomization.h"

#include "Asset/ClingNotebookAssetTypeActions.h"
#include "Asset/ClingScriptBlueprintAssetTypeActions.h"
#include "Asset/ClingTypedScriptAssetTypeActions.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "AssetToolsModule.h"
#include "BlueprintEditorSettings.h"
#include "Containers/Ticker.h"
#include "CoreGlobals.h"
#include "Editor.h"
#include "EditorSubsystem.h"
#include "Engine/Engine.h"
#include "GameMapsSettings.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "IAssetTools.h"
#include "Kismet2/ReloadUtilities.h"

#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/CoreDelegates.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "PropertyEditorModule.h"
#include "Settings/EditorLoadingSavingSettings.h"
#include "Subsystems/SubsystemCollection.h"
#include "UObject/Class.h"
#include "UObject/GarbageCollection.h"
#include "UObject/GarbageCollectionGlobals.h"
#include "UObject/UObjectGlobals.h"

#define LOCTEXT_NAMESPACE "FClingEditorModule"

namespace
{
DEFINE_LOG_CATEGORY_STATIC(LogClingStartupMap, Log, All);
DEFINE_LOG_CATEGORY_STATIC(LogClingScriptReinstance, Log, All);

FDelegateHandle StartupMapLoadHandle;
TUniquePtr<FAutoConsoleCommand> ScriptCacheReinstanceCommand;
const FName CachedScriptPackage(TEXT("/Script/UEClingCachedScripts"));

const TCHAR* GetReinstanceBlocker()
{
	if (!IsInGameThread() || !GIsEditor || !GEditor || !GIsRunning || GIsInitialLoad ||
		IsRunningCommandlet() || IsEngineExitRequested())
	{
		return TEXT("requires_running_editor_game_thread");
	}
	if (GEditor->IsPlaySessionInProgress() || GEditor->PlayWorld)
	{
		return TEXT("play_session");
	}
	if (GIsTransacting || GEditor->IsTransactionActive())
	{
		return TEXT("editor_transaction");
	}
	if (IsGarbageCollecting() || UE::GC::GIsIncrementalReachabilityPending)
	{
		return TEXT("garbage_collection");
	}
	if (UE::IsSavingPackage())
	{
		return TEXT("package_save");
	}
	if (IsLoading() || IsAsyncLoading())
	{
		return TEXT("package_load");
	}
	if (IsReloadActive())
	{
		return TEXT("reload_in_progress");
	}
	return nullptr;
}

// A typed script DLL is not an IModuleInterface. The engine's dynamic
// subsystem module watcher will not discover a late UEditorSubsystem.
// Activate only classes that explicitly opt in, outside the loader callback.
FDelegateHandle ScriptClassesChanged;
FTSTicker::FDelegateHandle PendingSubsystemActivation;

bool ActivateScriptEditorSubsystems(float)
{
	if (IsEngineExitRequested())
	{
		PendingSubsystemActivation.Reset();
		return false;
	}
	if (GetReinstanceBlocker())
	{
		return true;
	}
	PendingSubsystemActivation.Reset();
	const ClingFileScripts::FStatus Status = ClingFileScripts::GetStatus();
	for (const ClingFileScripts::FSourceClass& Source : Status.Classes)
	{
		UClass* Type = FindObject<UClass>(nullptr, *Source.ClassPath);
		if (Type && Type->IsChildOf(UEditorSubsystem::StaticClass())
			&& !Type->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists)
			&& Type->GetBoolMetaData(TEXT("UEClingAutoActivate"))
			&& !GEditor->GetEditorSubsystemBase(Type))
		{
			// The editor collection checks ShouldCreateSubsystem and owns
			// deinitialization. Body-only edits keep the live instance.
			FSubsystemCollectionBase::ActivateExternalSubsystem(Type);
		}
	}
	return false;
}

void QueueScriptEditorSubsystems()
{
	if (!PendingSubsystemActivation.IsValid() && !IsEngineExitRequested() && !IsRunningCommandlet())
	{
		PendingSubsystemActivation = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateStatic(&ActivateScriptEditorSubsystems));
	}
}

UBlueprintEditorSettings* GetBlueprintEditorSettings()
{
	// Some installed editor builds do not export this settings class's C++ thunk.
	UClass* SettingsClass = FindObject<UClass>(nullptr, TEXT("/Script/BlueprintGraph.BlueprintEditorSettings"));
	return SettingsClass ? static_cast<UBlueprintEditorSettings*>(SettingsClass->GetDefaultObject()) : nullptr;
}

bool ReinstanceTypedScript(UClass* Previous, TFunctionRef<UClass*()> Install)
{
	UBlueprintEditorSettings* Settings = GetBlueprintEditorSettings();
	if (!Previous || Previous->IsChildOf(UEngine::StaticClass()) || GetReinstanceBlocker() || !Settings)
	{
		return false;
	}
	const FString ClassPath = Previous->GetPathName();
	TGuardValue<TEnumAsByte<ESaveOnCompile>> SaveOnCompile(Settings->SaveOnCompile, SoC_Never);
	FClingScriptBlueprintDependencies Dependencies(*Previous);
	{
		FReload Reload(EActiveReloadType::Reinstancing, TEXT("UECling"), *GLog);
		// Native registration itself notifies and invokes the active FReload.
		UClass* Replacement = Install();
		if (!Replacement || Replacement == Previous || Replacement->GetPathName() != ClassPath ||
			Reload.GetReinstancedClasses().FindRef(Previous) != Replacement)
		{
			UE_LOG(LogClingScriptReinstance, Error, TEXT("Typed script native reinstancing did not replace %s"), *ClassPath);
			return false;
		}
		Reload.Finalize(false);
	}
	return Dependencies.Recompile();
}

void ReinstanceScriptCache(const TArray<FString>& Arguments)
{
	if (Arguments.Num() > 1)
	{
		UE_LOG(LogClingScriptReinstance, Warning, TEXT("script_cache reinstance_editor=rejected reason=invalid_arguments"));
		return;
	}
	if (const TCHAR* BusyReason = GetReinstanceBlocker())
	{
		UE_LOG(LogClingScriptReinstance, Warning, TEXT("script_cache reinstance_editor=rejected reason=%s"), BusyReason);
		return;
	}

	FClingRuntimeModule* Runtime = FModuleManager::GetModulePtr<FClingRuntimeModule>(TEXT("ClingRuntime"));
	if (!Runtime)
	{
		UE_LOG(LogClingScriptReinstance, Warning, TEXT("script_cache reinstance_editor=rejected reason=runtime_unavailable"));
		return;
	}
	UBlueprintEditorSettings* BlueprintSettings = GetBlueprintEditorSettings();
	if (!BlueprintSettings)
	{
		UE_LOG(LogClingScriptReinstance, Warning, TEXT("script_cache reinstance_editor=rejected reason=blueprint_settings_unavailable"));
		return;
	}

	UE_LOG(LogClingScriptReinstance, Display, TEXT("script_cache reinstance_editor=started"));
	const double StartedAt = FPlatformTime::Seconds();
	const FString StagedGeneration = Arguments.IsEmpty() ? FString() : Arguments[0];
	const bool bApplied = Runtime->ReinstanceScriptCache(StagedGeneration, [BlueprintSettings](const TMap<UClass*, UClass*>& OldToNewClasses)
	{
		UE_LOG(LogClingScriptReinstance, Display, TEXT("script_cache reinstance_engine=started classes=%d"), OldToNewClasses.Num());
		const double EngineStartedAt = FPlatformTime::Seconds();
		TGuardValue<TEnumAsByte<ESaveOnCompile>> SaveOnCompile(BlueprintSettings->SaveOnCompile, SoC_Never);
		FClingScriptBlueprintDependencies Dependencies(OldToNewClasses);
		{
			// Match the engine's Python-generated classes and scope BeginReload/EndReload to replacement.
			FReload Reload(EActiveReloadType::Reinstancing, TEXT(""), *GLog);
			for (const TPair<UClass*, UClass*>& Class : OldToNewClasses)
			{
				UE_LOG(LogClingScriptReinstance, Display, TEXT("script_cache reinstance_engine=notify old=%s new=%s"),
					*Class.Key->GetPathName(), *Class.Value->GetPathName());
				Reload.NotifyChange(Class.Value, Class.Key);
			}
			Reload.Reinstance();
			const TMap<UClass*, UClass*>& Reinstanced = Reload.GetReinstancedClasses();
			for (const TPair<UClass*, UClass*>& Class : OldToNewClasses)
			{
				if (Reinstanced.FindRef(Class.Key) != Class.Value)
				{
					UE_LOG(LogClingScriptReinstance, Error, TEXT("script_cache reinstance_engine=failed reason=missing_replacement class=%s"),
						*Class.Value->GetPathName());
					return false;
				}
			}
		}
		UE_LOG(LogClingScriptReinstance, Display, TEXT("script_cache reinstance_engine=complete elapsed_ms=%.3f"),
			(FPlatformTime::Seconds() - EngineStartedAt) * 1000.0);
		return Dependencies.Recompile();
	});
	UE_LOG(LogClingScriptReinstance, Display, TEXT("script_cache reinstance_editor=%s elapsed_ms=%.3f"),
		bApplied ? TEXT("applied") : TEXT("rejected"), (FPlatformTime::Seconds() - StartedAt) * 1000.0);
}

FString GetDefaultStartupMapPackage(ELoadLevelAtStartup::Type StartupMode)
{
	// Mirror FEditorFileUtils::LoadDefaultMapAtStartup before the map is loaded.
	FString StartupMap;
	if (StartupMode == ELoadLevelAtStartup::LastOpened)
	{
		GConfig->GetString(TEXT("EditorStartup"), TEXT("LastLevel"), StartupMap, GEditorPerProjectIni);
	}
	if (StartupMap.IsEmpty())
	{
		StartupMap = GetDefault<UGameMapsSettings>()->EditorStartupMap.GetLongPackageName();
	}
	return StartupMap;
}

FName FindCachedScriptReferencer(IAssetRegistry& Registry, FName StartupMap)
{
	using namespace UE::AssetRegistry;

	TSet<FName> Visited;
	Visited.Add(StartupMap);
	TArray<FName> Pending{StartupMap};
	while (!Pending.IsEmpty())
	{
		TArray<FString> Files;
		TArray<FName> PackagesOnDisk;
		for (FName Package : Pending)
		{
			FString Filename;
			if (FPackageName::DoesPackageExist(Package.ToString(), &Filename))
			{
				Files.Add(MoveTemp(Filename));
				PackagesOnDisk.Add(Package);
			}
		}
		if (Files.IsEmpty())
		{
			break;
		}

		// The startup map may be requested before the background scan reaches it.
		Registry.ScanFilesSynchronous(Files, /*bForceRescan=*/true);
		Pending.Reset();
		for (FName Package : PackagesOnDisk)
		{
			TArray<FName> Dependencies;
			Registry.GetDependencies(Package, Dependencies, EDependencyCategory::Package, EDependencyQuery::Hard);
			for (FName Dependency : Dependencies)
			{
				if (Dependency == CachedScriptPackage)
				{
					return Package;
				}
				if (!Dependency.IsNone() && !FPackageName::IsScriptPackage(Dependency.ToString()) &&
					!Visited.Contains(Dependency))
				{
					Visited.Add(Dependency);
					Pending.Add(Dependency);
				}
			}
		}
	}
	return NAME_None;
}

void GuardDefaultStartupMap(FCanLoadMap& CanLoadMap)
{
	const FClingRuntimeModule* Runtime = FModuleManager::GetModulePtr<FClingRuntimeModule>(TEXT("ClingRuntime"));
	const ELoadLevelAtStartup::Type StartupMode = GetDefault<UEditorLoadingSavingSettings>()->LoadLevelAtStartup;
	if (!CanLoadMap.Get() || StartupMode == ELoadLevelAtStartup::None ||
		!Runtime || !Runtime->IsConfiguredScriptCacheUnavailable())
	{
		return;
	}

	const FString StartupMap = GetDefaultStartupMapPackage(StartupMode);
	IAssetRegistry* Registry = IAssetRegistry::Get();
	if (!Registry || !FPackageName::IsValidLongPackageName(StartupMap, /*bIncludeReadOnlyRoots=*/true))
	{
		return;
	}
	const FName Referencer = FindCachedScriptReferencer(*Registry, FName(*StartupMap));
	if (!Referencer.IsNone())
	{
		CanLoadMap.SetFalse();
		UE_LOG(LogClingStartupMap, Warning, TEXT("script_cache startup_map=blocked map=%s dependency=%s importer=%s"),
			*StartupMap, *CachedScriptPackage.ToString(), *Referencer.ToString());
	}
}
}

void FClingEditorModule::StartupModule()
{
	StartupCommandExecutor();
	// OutputLog observes executor removal and must still be loaded when it fires.
	FCoreDelegates::OnEnginePreExit.AddRaw(this, &FClingEditorModule::ShutdownCommandExecutor);
	FModuleManager::LoadModuleChecked<FClingRuntimeModule>(TEXT("ClingRuntime"));
	ClingFileScripts::CanReinstanceTypedScript().BindLambda([] { return GetReinstanceBlocker() == nullptr; });
	ClingFileScripts::OnReinstanceTypedScript().BindStatic(&ReinstanceTypedScript);
	if (FParse::Param(FCommandLine::Get(), TEXT("UEClingExperimentalScriptReinstance")))
	{
		ScriptCacheReinstanceCommand = MakeUnique<FAutoConsoleCommand>(
			TEXT("UECling.ScriptCache.Reinstance"),
			TEXT("Apply a staged UECling script class layout by generation ID. Without an ID, use the published index."),
			FConsoleCommandWithArgsDelegate::CreateStatic(&ReinstanceScriptCache));
	}
	StartupMapLoadHandle = FEditorDelegates::OnEditorLoadDefaultStartupMap.AddStatic(&GuardDefaultStartupMap);
	FClingCodeEditorStyle::Initialize();
	
	FPropertyEditorModule& PropertyModule = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
	PropertyModule.RegisterCustomPropertyTypeLayout("CodeString", FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FCodeStringCustomization::MakeInstance));
	PropertyModule.RegisterCustomPropertyTypeLayout("ClingFunctionSignature", FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FClingFunctionSignatureCustomization::MakeInstance));

	RegisterAssetActions();
	ClingScriptWorkspaceMenu::Startup();
	ClingScriptClassBrowser::Startup();
	ScriptClassesChanged = ClingFileScripts::OnActiveClassChanged().AddStatic(&QueueScriptEditorSubsystems);
	if (!ClingFileScripts::GetStatus().Classes.IsEmpty())
	{
		QueueScriptEditorSubsystems();
	}
}

void FClingEditorModule::ShutdownModule()
{
	ClingFileScripts::OnActiveClassChanged().Remove(ScriptClassesChanged);
	ScriptClassesChanged.Reset();
	FTSTicker::RemoveTicker(PendingSubsystemActivation);
	PendingSubsystemActivation.Reset();
	ClingFileScripts::OnReinstanceTypedScript().Unbind();
	ClingFileScripts::CanReinstanceTypedScript().Unbind();
	ClingScriptClassBrowser::Shutdown();
	ClingScriptWorkspaceMenu::Shutdown();
	ScriptCacheReinstanceCommand.Reset();
	FEditorDelegates::OnEditorLoadDefaultStartupMap.Remove(StartupMapLoadHandle);
	StartupMapLoadHandle.Reset();
	FCoreDelegates::OnEnginePreExit.RemoveAll(this);
	UnregisterAssetActions();
	FPropertyEditorModule* PropertyModule = FModuleManager::GetModulePtr<FPropertyEditorModule>("PropertyEditor");
	if (PropertyModule)
	{
		PropertyModule->UnregisterCustomPropertyTypeLayout("CodeString");
		PropertyModule->UnregisterCustomPropertyTypeLayout("ClingFunctionSignature");
	}
	FClingCodeEditorStyle::Shutdown();
	ShutdownCommandExecutor();
}

void FClingEditorModule::StartupCommandExecutor()
{
	Executor = new FClingCommandExecutor();
	IModularFeatures::Get().RegisterModularFeature(IConsoleCommandExecutor::ModularFeatureName(), Executor);
}

void FClingEditorModule::ShutdownCommandExecutor()
{
	if (!Executor)
	{
		return;
	}
	IModularFeatures::Get().UnregisterModularFeature(IConsoleCommandExecutor::ModularFeatureName(), Executor);
	delete Executor;
	Executor = nullptr;
}

void FClingEditorModule::RegisterAssetActions()
{
	IAssetTools& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get();

	TSharedPtr<IAssetTypeActions> Action = MakeShareable(new FClingNotebookAssetTypeActions);
	AssetTools.RegisterAssetTypeActions(Action.ToSharedRef());
	RegisteredAssetActions.Add(Action);

	TSharedPtr<IAssetTypeActions> ScriptBlueprintAction = MakeShareable(new FClingScriptBlueprintAssetTypeActions);
	AssetTools.RegisterAssetTypeActions(ScriptBlueprintAction.ToSharedRef());
	RegisteredAssetActions.Add(ScriptBlueprintAction);

	TSharedRef<IAssetTypeActions> TypedScriptAction = MakeShared<FClingTypedScriptAssetTypeActions>();
	AssetTools.RegisterAssetTypeActions(TypedScriptAction);
	RegisteredAssetActions.Add(TypedScriptAction);
}

void FClingEditorModule::UnregisterAssetActions()
{
	if (FModuleManager::Get().IsModuleLoaded("AssetTools"))
	{
		IAssetTools& AssetTools = FModuleManager::GetModuleChecked<FAssetToolsModule>("AssetTools").Get();
		for (auto& Action : RegisteredAssetActions)
		{
			AssetTools.UnregisterAssetTypeActions(Action.ToSharedRef());
		}
	}
	RegisteredAssetActions.Empty();
}
#undef LOCTEXT_NAMESPACE
    
IMPLEMENT_MODULE(FClingEditorModule, ClingEditor)
