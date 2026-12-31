#include "ClingEditor.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptBlueprintDependencies.h"
#include "ClingPropertyMigration.h"
#include "ClingNativeBatch.h"
#include "ClingScriptClassBrowser.h"
#include "ClingScriptWorkspaceMenu.h"

#include "ClingRuntime.h"
#include "ClingConsoleAssist.h"
#include "CppHighLight/CodeEditorStyle.h"
#include "ClingEditor/Public/ClingCommandExecutor.h"
#include "Customization/CodeStringCustomization.h"
#include "Customization/ClingFunctionSignatureCustomization.h"

#include "Asset/ClingNotebookAssetTypeActions.h"
#include "Asset/ClingScriptBlueprintAssetTypeActions.h"
#include "Asset/ClingScriptMCP.h"
#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingScriptDocument.h"
#include "ClingMethodBuild.h"
#include "ClingPcmPreparation.h"
#include "ClingScriptBlueprint.h"
#include "Blueprint/WidgetTree.h"
#include "WidgetBlueprint.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Asset/ClingStructEditor.h"
#include "Asset/ClingTypedScriptAssetTypeActions.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "AssetToolsModule.h"
#include "BlueprintEditorSettings.h"
#include "Containers/Ticker.h"
#include "CoreGlobals.h"
#include "Editor.h"
#include "EditorSubsystem.h"
#include "Engine/Engine.h"
#include "GameFramework/Actor.h"
#include "GameMapsSettings.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "IAssetTools.h"
#include "Kismet2/ReloadUtilities.h"

#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/CoreDelegates.h"
#include "Misc/NamePermissionList.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "PropertyEditorModule.h"
#include "Settings/EditorLoadingSavingSettings.h"
#include "Subsystems/SubsystemCollection.h"
#include "Subsystems/Subsystem.h"
#include "UObject/Class.h"
#include "UObject/GarbageCollection.h"
#include "UObject/GarbageCollectionGlobals.h"
#include "UObject/LinkerLoad.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UObject/Package.h"
#include "UObject/UObjectIterator.h"

#define LOCTEXT_NAMESPACE "FClingEditorModule"

namespace
{
DEFINE_LOG_CATEGORY_STATIC(LogClingStartupMap, Log, All);
DEFINE_LOG_CATEGORY_STATIC(LogClingScriptReinstance, Log, All);

FDelegateHandle StartupMapLoadHandle;
FDelegateHandle FileScriptMapHandle;
FDelegateHandle FileScriptImportHandle;
FDelegateHandle FileScriptPackageHandle;
const FName SaveGuardOwner(TEXT("UEClingMissingScriptTypes"));
TSet<FName> IncompletePackages;
FDelegateHandle BeforeScriptPlayHandle;
FDelegateHandle WidgetInitHandle;
FDelegateHandle WidgetOpenHandle;
TWeakObjectPtr<UAssetEditorSubsystem> WidgetEditors;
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

// CallInEditor actions are reachable from an Actor's Details panel before
// the first PIE or script tab. Queue only classes with an instance in the
// current editor world. Never load a package while discovering candidates.
namespace MapScripts
{
	FDelegateHandle Opened, Exiting;
	FTSTicker::FDelegateHandle TickHandle;
	bool bScan = false;
	TArray<TWeakObjectPtr<UClingScriptBlueprint>> Queue;
	TWeakObjectPtr<UClingScriptBlueprint> Active;
	TWeakObjectPtr<UWorld> ActiveWorld;
	FGuid Revision;
	TUniquePtr<FClingMethodBuild> Work;

	bool IsCandidate(const UClingScriptBlueprint* Script)
	{
		constexpr EObjectFlags Pending = RF_NeedLoad | RF_NeedPostLoad | RF_NeedPostLoadSubobjects;
		return IsValid(Script) && Script->bNativeMethod && !Script->HasCompiledMethod() &&
			!Script->bBeingCompiled && Script->IsAsset() && !Script->HasAnyFlags(Pending) &&
			IsValid(Script->GeneratedClass) && !Script->GeneratedClass->HasAnyFlags(Pending) &&
			Script->GeneratedClass->IsChildOf(AActor::StaticClass());
	}

	bool HasInstance(const UClingScriptBlueprint& Script, UWorld* World)
	{
		TArray<UObject*> Actors;
		GetObjectsOfClass(Script.GeneratedClass, Actors, true,
			RF_ClassDefaultObject | RF_ArchetypeObject | RF_NeedLoad | RF_NeedPostLoad | RF_NeedPostLoadSubobjects);
		return Actors.ContainsByPredicate([World](UObject* Object)
		{
			const AActor* Actor = Cast<AActor>(Object);
			return IsValid(Actor) && !Actor->IsActorBeingDestroyed() && Actor->GetWorld() == World;
		});
	}

	void Collect(UWorld* World)
	{
		for (TObjectIterator<UClingScriptBlueprint> It; It; ++It)
		{
			if (!IsCandidate(*It)) continue;
			for (TFieldIterator<UFunction> Fn(It->GeneratedClass, EFieldIterationFlags::None); Fn; ++Fn)
			{
				if (Fn->NumParms == 0 && Fn->GetBoolMetaData(TEXT("CallInEditor")))
				{
					if (HasInstance(**It, World)) Queue.Emplace(*It);
					break;
				}
			}
		}
	}

	void Cancel()
	{
		if (TickHandle.IsValid()) FTSTicker::GetCoreTicker().RemoveTicker(TickHandle);
		TickHandle.Reset();
		Queue.Reset();
		bScan = false;
		Work.Reset(); // FClingMethodBuild declines any pending game-thread handoff.
		Active.Reset();
		ActiveWorld.Reset();
	}

	bool Tick(float)
	{
		if (IsEngineExitRequested())
		{
			TickHandle.Reset();
			return false;
		}
		if (GetReinstanceBlocker() || FUObjectThreadContext::Get().IsRoutingPostLoad) return true;
		UWorld* World = GEditor->GetEditorWorldContext().World();
		if (Work)
		{
			const auto Stale = [World]()
			{
				return bScan || !World || ActiveWorld.Get() != World || !IsCandidate(Active.Get()) ||
					Active->MethodRevision != Revision;
			};
			if (!Work->Poll(Stale())) return true;
			if (Work->WasCancelled() || Stale() || !HasInstance(*Active.Get(), World))
			{
				Work->Trace.Finish(TEXT("superseded"));
			}
			else
			{
				TStrongObjectPtr<UClingScriptBlueprint> Script(Active.Get());
				FString Error;
				// The receipt and the generated code are both checked again.
				const bool bOK = FClingScriptDocument::RestoreAccepted(*Script, Error, Work.Get());
				Work->Trace.Finish(bOK ? TEXT("complete") : TEXT("failed"));
				if (!bOK && !Error.IsEmpty())
					UE_LOG(LogTemp, Warning, TEXT("Map script restore failed for %s: %s"), *Script->GetPathName(), *Error);
			}
			Work.Reset();
			Active.Reset();
			ActiveWorld.Reset();
			return true;
		}
		if (bScan)
		{
			bScan = false;
			if (World) Collect(World);
		}
		while (World && !Queue.IsEmpty())
		{
			auto* Script = Queue.Pop().Get();
			if (!IsCandidate(Script) || !HasInstance(*Script, World)) continue;
			FString Error;
			if (!FClingScriptDocument::BeginAcceptedRestore(*Script, Work, Error))
			{
				if (!Error.IsEmpty())
					UE_LOG(LogTemp, Warning, TEXT("Map script preparation failed for %s: %s"), *Script->GetPathName(), *Error);
				continue;
			}
			Active = Script;
			ActiveWorld = World;
			Revision = Script->MethodRevision;
			UE_LOG(LogTemp, Display, TEXT("Preparing accepted CallInEditor methods for %s"), *Script->GetPathName());
			return true;
		}
		TickHandle.Reset();
		return false;
	}

	void OnOpened(const FString&, bool)
	{
		if (IsRunningCommandlet() || IsEngineExitRequested() ||
			FParse::Param(FCommandLine::Get(), TEXT("NoClingMethodRestore"))) return;
		Queue.Reset();
		bScan = true;
		if (!TickHandle.IsValid())
			TickHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateStatic(&Tick), 0.05f);
	}
}

// A Widget Blueprint can be opened before its scripted controls. Their
// reflected fields survive a reload but the C++ constructor is process-local.
// Collect loaded template classes first: restoring one can replace the tree.
void RestoreWidgetScripts(UObject* Asset)
{
	auto* Screen = Cast<UWidgetBlueprint>(Asset);
	// A separate async package may be streaming while the editor opens this
	// fully loaded asset. Never re-enter the loader or touch unfinished templates.
	constexpr EObjectFlags PendingFlags = RF_NeedLoad | RF_NeedPostLoad | RF_NeedPostLoadSubobjects;
	if (!Screen || !IsInGameThread() || Screen->HasAnyFlags(PendingFlags) || !Screen->WidgetTree ||
		Screen->WidgetTree->HasAnyFlags(PendingFlags) || UE::GC::GIsIncrementalReachabilityPending ||
		IsGarbageCollecting() || UE::IsSavingPackage() || IsLoading() || FUObjectThreadContext::Get().IsRoutingPostLoad ||
		!GEditor || GEditor->PlayWorld || GIsTransacting || IsReloadActive()) return;
	TSet<UClingScriptBlueprint*> Seen;
	TArray<TStrongObjectPtr<UClingScriptBlueprint>> Pending;
	Screen->WidgetTree->ForEachWidget([&](UWidget* Widget)
	{
		if (!Widget || Widget->HasAnyFlags(PendingFlags)) return;
		for (UClass* Class = Widget->GetClass(); Class && !Class->HasAnyClassFlags(CLASS_Native); Class = Class->GetSuperClass())
		{
			auto* Script = Cast<UClingScriptBlueprint>(Class->ClassGeneratedBy);
			if (!Script) continue;
			if (Script->IsAsset() && !Script->HasAnyFlags(PendingFlags) && !Class->HasAnyFlags(PendingFlags) &&
				!Script->HasCompiledMethod() && !Seen.Contains(Script))
			{
				Seen.Add(Script);
				Pending.Emplace(Script);
			}
			break;
		}
	});
	for (const auto& Script : Pending)
	{
		FString Error;
		if (!FClingScriptDocument::RestoreAccepted(*Script, Error) && !Error.IsEmpty())
			UE_LOG(LogTemp, Warning, TEXT("UMG preview could not restore %s: %s"), *Script->GetPathName(), *Error);
	}
}

void RegisterWidgetRestore()
{
	if (!GEditor || WidgetOpenHandle.IsValid()) return;
	if (auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>())
	{
		WidgetEditors = Editors;
		WidgetOpenHandle = Editors->OnAssetEditorRequestedOpen().AddStatic(&RestoreWidgetScripts);
	}
}

// The script package is outside FModuleManager. Populate only opted-in
// types using the engine's own initialized collections at a safe point.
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
#if PLATFORM_WINDOWS
	ClingFileScripts::ActivatePendingScriptModule();
#endif
	const ClingFileScripts::FStatus Status = ClingFileScripts::GetStatus();
	for (const ClingFileScripts::FSourceClass& Source : Status.Classes)
	{
		UClass* Type = FindObject<UClass>(nullptr, *Source.ClassPath);
		if (Type && Type->IsChildOf(USubsystem::StaticClass())
			&& !Type->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists)
			&& Type->GetBoolMetaData(TEXT("UEClingAutoActivate")))
		{
			// Existing instances remain in the collection. UE checks
			// ShouldCreateSubsystem and owns deinitialization.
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

void OnScriptPackagePhase(ClingFileScripts::EPackagePhase Phase, const ClingFileScripts::FPackageChange& Change,
	TArray<FString>&)
{
	using namespace ClingFileScripts;
	if (Phase == EPackagePhase::Deactivating)
	{
		// Reusing the collection entry would also keep the original vtable
		// when a full replacement has a new implementation for this service.
		for (const FString& Path : Change.RestartedServices)
		{
			UClass* Class = FindObjectSafe<UClass>(nullptr, *Path);
			if (Class && Class->IsChildOf(USubsystem::StaticClass()) && Class->GetBoolMetaData(TEXT("UEClingAutoActivate")))
			{
				FSubsystemCollectionBase::DeactivateExternalSubsystem(Class);
			}
		}
	}
	else if (Phase == EPackagePhase::Committed || Phase == EPackagePhase::Cancelled)
	{
		if (Change.Edit != EPackageEdit::Functions) QueueScriptEditorSubsystems();
	}
}

UBlueprintEditorSettings* GetBlueprintEditorSettings()
{
	// Some installed editor builds do not export this settings class's C++ thunk.
	UClass* SettingsClass = FindObject<UClass>(nullptr, TEXT("/Script/BlueprintGraph.BlueprintEditorSettings"));
	return SettingsClass ? static_cast<UBlueprintEditorSettings*>(SettingsClass->GetDefaultObject()) : nullptr;
}

ClingFileScripts::EReinstanceResult ReinstanceTypedScript(UClass* Previous, TFunctionRef<UClass*()> Install)
{
	using ClingFileScripts::EReinstanceResult;
	UBlueprintEditorSettings* Settings = GetBlueprintEditorSettings();
	if (!Previous || Previous->IsChildOf(UEngine::StaticClass()) || GetReinstanceBlocker() || !Settings)
	{
		return EReinstanceResult::Failed;
	}
	const FString ClassPath = Previous->GetPathName();
	TGuardValue<TEnumAsByte<ESaveOnCompile>> SaveOnCompile(Settings->SaveOnCompile, SoC_Never);
	FClingScriptBlueprintDependencies Dependencies(*Previous);
	FClingPropertyMigration PropertyMigration(Previous);
	UClass* Replacement = nullptr;
	{
		FReload Reload(EActiveReloadType::Reinstancing, TEXT("UECling"), *GLog);
		if (!Reload.GetEnableReinstancing(false))
		{
			return EReinstanceResult::Failed;
		}
		// Native registration itself notifies and invokes the active FReload.
		Replacement = Install();
		if (!Replacement || Replacement == Previous || Replacement->GetPathName() != ClassPath ||
			Reload.GetReinstancedClasses().FindRef(Previous) != Replacement)
		{
			UE_LOG(LogClingScriptReinstance, Error, TEXT("Typed script native reinstancing did not replace %s"), *ClassPath);
			return EReinstanceResult::Failed;
		}
		const int32 Rebound = FClingPropertyMigration::RebindPackageTypes(Previous, Replacement);
		UE_LOG(LogClingScriptReinstance, Display, TEXT("Property reload class=%s updated_type_references=%d"), *ClassPath, Rebound);
		Reload.Finalize(false);
	}
	const bool bBlueprintsReady = Dependencies.Recompile();
	PropertyMigration.Apply(Replacement);
	return bBlueprintsReady ? EReinstanceResult::Installed : EReinstanceResult::BlueprintErrors;
}

// Opt-in only. A type change does not tell the Editor how to rebuild a
// project's own column store. Let live actors use an explicit editor method.
bool CollectSchemaCallbacks(UScriptStruct* Schema, TArray<UFunction*>& Functions)
{
	TArray<UObject*> Members;
	GetObjectsWithOuter(Schema->GetOutermost(), Members, EGetObjectsFlags::IncludeNestedObjects);
	for (UObject* Member : Members)
	{
		UFunction* Function = Cast<UFunction>(Member);
		if (!Function || Function->GetMetaData(TEXT("UEClingOnSchemaExtended")) != Schema->GetName())
		{
			continue;
		}
		UClass* Owner = Function->GetOuterUClass();
		if (!Owner || !Owner->IsChildOf(AActor::StaticClass()) || !Function->GetBoolMetaData(TEXT("CallInEditor")) ||
			Function->NumParms != 0 || !Function->HasAllFunctionFlags(FUNC_Native) ||
			Function->HasAnyFunctionFlags(FUNC_Static | FUNC_Delegate | FUNC_Net | FUNC_Event))
		{
			UE_LOG(LogClingScriptReinstance, Warning, TEXT("Expected a parameterless CallInEditor actor method for %s"),
				*Function->GetPathName());
			return false;
		}
		Functions.Add(Function);
	}
	return true;
}

void NotifySchemaUsers(const TArray<UFunction*>& Functions)
{
	UWorld* World = GEditor->GetEditorWorldContext().World();
	if (!World)
	{
		return;
	}
	for (UFunction* Function : Functions)
	{
		TArray<UObject*> Objects;
		GetObjectsOfClass(Function->GetOuterUClass(), Objects, false,
			RF_ClassDefaultObject | RF_ArchetypeObject | RF_NeedLoad | RF_NeedPostLoad);
		TArray<TWeakObjectPtr<AActor>> Actors;
		for (UObject* Object : Objects)
		{
			AActor* Actor = Cast<AActor>(Object);
			if (IsValid(Actor) && Actor->GetWorld() == World)
			{
				Actors.Add(Actor);
			}
		}
		int32 Count = 0;
		for (const TWeakObjectPtr<AActor>& Weak : Actors)
		{
			AActor* Actor = Weak.Get();
			if (Actor && !Actor->IsActorBeingDestroyed() && Actor->GetWorld() == World)
			{
				Actor->ProcessEvent(Function, nullptr);
				++Count;
			}
		}
		UE_LOG(LogClingScriptReinstance, Display, TEXT("Schema callback function=%s instances=%d"), *Function->GetPathName(), Count);
	}
}

bool ExtendScriptSchema(UScriptStruct* Previous, TFunctionRef<UScriptStruct*()> Install)
{
	UBlueprintEditorSettings* Settings = GetBlueprintEditorSettings();
	if (!Previous || GetReinstanceBlocker() || !Settings)
	{
		return false;
	}
	const FString Path = Previous->GetPathName();
	const int32 Size = Previous->GetStructureSize();
	TGuardValue<TEnumAsByte<ESaveOnCompile>> SaveOnCompile(Settings->SaveOnCompile, SoC_Never);
	TArray<UFunction*> Callbacks;
	if (!CollectSchemaCallbacks(Previous, Callbacks))
	{
		return false;
	}
	{
		FReload Reload(EActiveReloadType::Reinstancing, TEXT("UECling"), *GLog);
		if (!Reload.GetEnableReinstancing(false))
		{
			return false;
		}
		UScriptStruct* Next = Install();
		if (!Next || Next == Previous || Next->GetPathName() != Path || Next->GetStructureSize() <= Size ||
			!Next->GetCppStructOps() || Next->GetCppStructOps()->GetSize() != Next->GetStructureSize() ||
			!(Previous->StructFlags & STRUCT_NewerVersionExists))
		{
			UE_LOG(LogClingScriptReinstance, Error, TEXT("Schema replacement did not complete for %s"), *Path);
			return false;
		}
		UE_LOG(LogClingScriptReinstance, Display, TEXT("Schema reload type=%s size=%d->%d"), *Path, Size, Next->GetStructureSize());
		Reload.Finalize(false);
	}
	NotifySchemaUsers(Callbacks);
	return true;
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

FName FindScriptReferencer(IAssetRegistry& Registry, FName StartupMap, FName ScriptPackage)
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
				if (Dependency == ScriptPackage)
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
	const FName Referencer = FindScriptReferencer(*Registry, FName(*StartupMap), CachedScriptPackage);
	if (!Referencer.IsNone())
	{
		CanLoadMap.SetFalse();
		UE_LOG(LogClingStartupMap, Warning, TEXT("script_cache startup_map=blocked map=%s dependency=%s importer=%s"),
			*StartupMap, *CachedScriptPackage.ToString(), *Referencer.ToString());
	}
}

// Both the configured startup map and an explicit command-line map pass
// through OnMapLoad. The latter skips OnEditorLoadDefaultStartupMap.
void GuardFileScriptMap(const FString& File, FCanLoadMap& CanLoadMap)
{
	const FName Script = ClingFileScripts::GetStartupPackage();
	if (!CanLoadMap.Get() || Script.IsNone() || ClingFileScripts::HasCanonicalTypes()) return;
	FString Map;
	if (!FPackageName::TryConvertToMountedPath(File, nullptr, &Map, nullptr, nullptr, nullptr)) return;
	IAssetRegistry* Registry = IAssetRegistry::Get();
	const FName Referencer = Registry ? FindScriptReferencer(*Registry, FName(*Map), Script) : FName(*Map);
	if (Referencer.IsNone()) return;
	const bool bReady = ClingFileScripts::EnsureStartupTypes();
	if (!bReady) CanLoadMap.SetFalse();
	UE_LOG(LogClingStartupMap, Display, TEXT("file_script startup_map=%s map=%s dependency=%s importer=%s"),
		bReady ? TEXT("ready") : TEXT("blocked"), *Map, *Script.ToString(), *Referencer.ToString());
	if (!bReady)
	{
		UE_LOG(LogClingStartupMap, Warning, TEXT("Skipped %s to protect its script data. Fix the script build and reopen the map."), *Map);
	}
}

void OnFileScriptImport(FName Package)
{
	if (!Package.IsNone() && Package == ClingFileScripts::GetStartupPackage() &&
		!ClingFileScripts::EnsureStartupTypes())
	{
		UE_LOG(LogClingStartupMap, Warning, TEXT("file_script import=unavailable dependency=%s. Reload affected assets after fixing the build."), *Package.ToString());
	}
}

#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
// 5.8 has no linker notification for a missing /Script import. Before a
// synchronous load, check only this package's indexed hard dependencies.
// Never force a rescan or load another asset here. Maps have their own
// transitive check, and the end-load save guard still covers missed imports.
void OnFileScriptSyncLoad(const FString& PackageName)
{
	using namespace UE::AssetRegistry;
	const FName Script = ClingFileScripts::GetStartupPackage();
	if (Script.IsNone() || ClingFileScripts::HasCanonicalTypes()) return;
	const FName Package(*PackageName);
	if (Package != Script)
	{
		IAssetRegistry* Registry = IAssetRegistry::Get();
		TArray<FName> Imports;
		if (!Registry || !Registry->GetDependencies(Package, Imports, EDependencyCategory::Package, EDependencyQuery::Hard) ||
			!Imports.Contains(Script)) return;
	}
	OnFileScriptImport(Script);
}
#endif

// An ordinary LoadPackage has no veto like OnMapLoad. Protect only packages
// which actually imported the missing module, using the editor's existing
// save filter. A successful build alone cannot repair a deserialized object.
void GuardIncompleteScriptPackages(const FEndLoadPackageContext& Context)
{
	const FName Script = ClingFileScripts::GetStartupPackage();
	const bool bReady = ClingFileScripts::HasCanonicalTypes();
	if (Script.IsNone() || (bReady && IncompletePackages.IsEmpty())) return;
	for (UPackage* Package : Context.LoadedPackages)
	{
		if (!Package) continue;
		const FName Name = Package->GetFName();
		if (bReady && !IncompletePackages.Contains(Name)) continue;
		const FLinkerLoad* Linker = Package->GetLinker();
		if (!Linker) continue;
		const bool bImports = Linker->ImportMap.ContainsByPredicate([Script](const FObjectImport& Import)
		{
			return (Import.OuterIndex.IsNull() && Import.ObjectName == Script) || Import.ClassPackage == Script;
		});
		if (!bReady && bImports && !IncompletePackages.Contains(Name))
		{
			IncompletePackages.Add(Name);
			FAssetToolsModule::GetModule().Get().GetWritableFolderPermissionList()->AddDenyListItem(SaveGuardOwner, Name);
			UE_LOG(LogClingStartupMap, Warning, TEXT("file_script save=blocked package=%s. Reload it after fixing the build."), *Name.ToString());
		}
		else if (bReady && IncompletePackages.Remove(Name))
		{
			FAssetToolsModule::GetModule().Get().GetWritableFolderPermissionList()->RemoveDenyListItem(SaveGuardOwner, Name);
		}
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
	ClingFileScripts::OnCheckScriptPropertyUsers().BindStatic(&FClingScriptBlueprintDependencies::CheckPropertyUsers);
	ClingFileScripts::OnReinstanceTypedScript().BindStatic(&ReinstanceTypedScript);
	ClingFileScripts::OnReinstanceNativeBatch().BindLambda([](const ClingFileScripts::FNativeBatch& Batch, TFunctionRef<bool()> Install)
	{
		UBlueprintEditorSettings* Settings = GetBlueprintEditorSettings();
		if (GetReinstanceBlocker() || !Settings) return ClingFileScripts::EReinstanceResult::Failed;
		TGuardValue<TEnumAsByte<ESaveOnCompile>> SaveOnCompile(Settings->SaveOnCompile, SoC_Never);
		return ClingNativeBatch::Apply(Batch, Install);
	});
	ClingFileScripts::OnExtendScriptSchema().BindStatic(&ExtendScriptSchema);
	if (FParse::Param(FCommandLine::Get(), TEXT("UEClingExperimentalScriptReinstance")))
	{
		ScriptCacheReinstanceCommand = MakeUnique<FAutoConsoleCommand>(
			TEXT("UECling.ScriptCache.Reinstance"),
			TEXT("Apply a staged UECling script class layout by generation ID. Without an ID, use the published index."),
			FConsoleCommandWithArgsDelegate::CreateStatic(&ReinstanceScriptCache));
	}
	MapScripts::Opened = FEditorDelegates::OnMapOpened.AddStatic(&MapScripts::OnOpened);
#if PLATFORM_WINDOWS
	ClingPcm::PrimeEditorIndex();
#endif
	MapScripts::Exiting = FCoreDelegates::OnEnginePreExit.AddStatic(&MapScripts::Cancel);
	BeforeScriptPlayHandle = FEditorDelegates::PreBeginPIE.AddLambda([](bool bSimulate)
	{
		MapScripts::Cancel();
		FClingScriptDocument::BeforePlay(bSimulate);
	});
	RegisterWidgetRestore();
	if (!WidgetOpenHandle.IsValid())
		WidgetInitHandle = FCoreDelegates::GetOnPostEngineInit().AddStatic(&RegisterWidgetRestore);
	StartupMapLoadHandle = FEditorDelegates::OnEditorLoadDefaultStartupMap.AddStatic(&GuardDefaultStartupMap);
	FileScriptMapHandle = FEditorDelegates::OnMapLoad.AddStatic(&GuardFileScriptMap);
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
	FileScriptImportHandle = FCoreDelegates::OnSyncLoadPackage.AddStatic(&OnFileScriptSyncLoad);
#else
	FileScriptImportHandle = FCoreUObjectDelegates::OnImportScriptPackage.AddStatic(&OnFileScriptImport);
#endif
	FileScriptPackageHandle = FCoreUObjectDelegates::OnEndLoadPackage.AddStatic(&GuardIncompleteScriptPackages);
	FClingCodeEditorStyle::Initialize();
	
	FPropertyEditorModule& PropertyModule = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
	PropertyModule.RegisterCustomClassLayout("MyTestInterpreter", FOnGetDetailCustomizationInstance::CreateStatic(&FClingSnippetDetails::MakeInstance));
	PropertyModule.RegisterCustomClassLayout("K2Node_ExecuteCppScript", FOnGetDetailCustomizationInstance::CreateStatic(&FClingSnippetDetails::MakeInstance));
	PropertyModule.RegisterCustomPropertyTypeLayout("CodeString", FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FCodeStringCustomization::MakeInstance));
	PropertyModule.RegisterCustomPropertyTypeLayout("ClingFunctionSignature", FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FClingFunctionSignatureCustomization::MakeInstance));

	RegisterAssetActions();
	ClingScriptMCP::Startup();
	ClingScriptWorkspaceMenu::Startup();
	ClingScriptClassBrowser::Startup();
	ScriptClassesChanged = ClingFileScripts::OnPackageLifecycle().AddStatic(&OnScriptPackagePhase);
	if (!ClingFileScripts::GetStatus().Classes.IsEmpty())
	{
		QueueScriptEditorSubsystems();
	}
}

void FClingEditorModule::ShutdownModule()
{
	ClingScriptMCP::Shutdown();
	ClingFileScripts::OnPackageLifecycle().Remove(ScriptClassesChanged);
	ScriptClassesChanged.Reset();
	FTSTicker::RemoveTicker(PendingSubsystemActivation);
	PendingSubsystemActivation.Reset();
	ClingFileScripts::OnExtendScriptSchema().Unbind();
	ClingFileScripts::OnReinstanceTypedScript().Unbind();
	ClingFileScripts::OnReinstanceNativeBatch().Unbind();
	ClingFileScripts::OnCheckScriptPropertyUsers().Unbind();
	ClingFileScripts::CanReinstanceTypedScript().Unbind();
	ClingScriptClassBrowser::Shutdown();
	ClingScriptWorkspaceMenu::Shutdown();
	ScriptCacheReinstanceCommand.Reset();
	FEditorDelegates::OnEditorLoadDefaultStartupMap.Remove(StartupMapLoadHandle);
	StartupMapLoadHandle.Reset();
	FEditorDelegates::OnMapLoad.Remove(FileScriptMapHandle);
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
	FCoreDelegates::OnSyncLoadPackage.Remove(FileScriptImportHandle);
#else
	FCoreUObjectDelegates::OnImportScriptPackage.Remove(FileScriptImportHandle);
#endif
	FCoreUObjectDelegates::OnEndLoadPackage.Remove(FileScriptPackageHandle);
	if (auto* Tools = FModuleManager::GetModulePtr<FAssetToolsModule>(TEXT("AssetTools")))
	{
		Tools->Get().GetWritableFolderPermissionList()->UnregisterOwner(SaveGuardOwner);
	}
	IncompletePackages.Reset();
	FEditorDelegates::PreBeginPIE.Remove(BeforeScriptPlayHandle);
	FEditorDelegates::OnMapOpened.Remove(MapScripts::Opened);
	FCoreDelegates::OnEnginePreExit.Remove(MapScripts::Exiting);
	MapScripts::Cancel();
	FCoreDelegates::GetOnPostEngineInit().Remove(WidgetInitHandle);
	if (WidgetEditors.IsValid()) WidgetEditors->OnAssetEditorRequestedOpen().Remove(WidgetOpenHandle);
	WidgetOpenHandle.Reset();
	WidgetInitHandle.Reset();
	WidgetEditors.Reset();
	FClingScriptDocument::DisconnectUndo();
	BeforeScriptPlayHandle.Reset();
	FCoreDelegates::OnEnginePreExit.RemoveAll(this);
	UnregisterAssetActions();
	FPropertyEditorModule* PropertyModule = FModuleManager::GetModulePtr<FPropertyEditorModule>("PropertyEditor");
	if (PropertyModule)
	{
		PropertyModule->UnregisterCustomClassLayout("MyTestInterpreter");
		PropertyModule->UnregisterCustomClassLayout("K2Node_ExecuteCppScript");
		PropertyModule->UnregisterCustomPropertyTypeLayout("CodeString");
		PropertyModule->UnregisterCustomPropertyTypeLayout("ClingFunctionSignature");
	}
	FClingCodeEditorStyle::Shutdown();
	ShutdownCommandExecutor();
}

void FClingEditorModule::StartupCommandExecutor()
{
	Executor = new FClingCommandExecutor();
	ConsoleCompletionHandle = FClingRuntimeModule::Get().OnConsoleCommitted.AddRaw(Executor, &FClingCommandExecutor::OnConsoleCommitted);
	IModularFeatures::Get().RegisterModularFeature(IConsoleCommandExecutor::ModularFeatureName(), Executor);
}

void FClingEditorModule::ShutdownCommandExecutor()
{
	if (!Executor)
	{
		return;
	}
	if (auto* Runtime = FModuleManager::GetModulePtr<FClingRuntimeModule>(TEXT("ClingRuntime")))
		Runtime->OnConsoleCommitted.Remove(ConsoleCompletionHandle);
	ClingConsoleAssist::Commit(FString());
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
	FClingActorScriptEditor::RegisterComponentMenu();
	RegisteredAssetActions.Add(ScriptBlueprintAction);

	TSharedRef<IAssetTypeActions> StructAction = MakeShared<FClingStructActions>();
	AssetTools.RegisterAssetTypeActions(StructAction);
	RegisteredAssetActions.Add(StructAction);

	TSharedRef<IAssetTypeActions> TypedScriptAction = MakeShared<FClingTypedScriptAssetTypeActions>();
	AssetTools.RegisterAssetTypeActions(TypedScriptAction);
	RegisteredAssetActions.Add(TypedScriptAction);
}

void FClingEditorModule::UnregisterAssetActions()
{
	FClingActorScriptEditor::UnregisterComponentMenu();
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
