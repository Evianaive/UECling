#include "ClingScriptWorkspaceMenu.h"
#include "ClingCompileTimeline.h"
#include "ClingPcmNotifications.h"

#include "Asset/ClingScriptBlueprintFactory.h"
#include "AssetToolsModule.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptBlueprint.h"
#include "ClingScriptBlueprintDependencies.h"
#include "ClingSourceAccess.h"
#include "ContentBrowserMenuContexts.h"
#include "ContentBrowserModule.h"
#include "Framework/Commands/UIAction.h"
#include "HAL/PlatformProcess.h"
#include "IAssetTools.h"
#include "IContentBrowserSingleton.h"
#include "Misc/MessageDialog.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "ToolMenu.h"
#include "ToolMenuSection.h"
#include "ToolMenus.h"
#include "UObject/Class.h"
#include "UObject/UObjectGlobals.h"

#define LOCTEXT_NAMESPACE "ClingScriptWorkspaceMenu"

namespace ClingScriptWorkspaceMenu
{
namespace
{
const FName MenuOwner(TEXT("UECling.ScriptWorkspace"));
FDelegateHandle MenuStartupHandle;

void OpenWorkspace()
{
	FString Path;
	FString Error;
	const FText Title = LOCTEXT("WorkspaceTitle", "UECling Script Workspace");
	if (!ClingFileScripts::PrepareWorkspace(Path, Error) || Path.IsEmpty())
	{
		FMessageDialog::Open(EAppMsgType::Ok,
			Error.IsEmpty() ? LOCTEXT("WorkspaceUnavailable", "The script workspace is unavailable.") : FText::FromString(Error),
			Title);
		return;
	}

	if (FPaths::DirectoryExists(Path))
	{
		FPlatformProcess::ExploreFolder(*Path);
		return;
	}
	if (FPaths::FileExists(Path))
	{
		if (!FPlatformProcess::LaunchFileInDefaultExternalApplication(*Path, nullptr, ELaunchVerb::Open, false))
		{
			FPlatformProcess::ExploreFolder(*FPaths::GetPath(Path));
		}
		return;
	}

	FMessageDialog::Open(EAppMsgType::Ok,
		FText::Format(LOCTEXT("WorkspaceMissing", "The workspace could not be found at {0}."), FText::FromString(Path)),
		Title);
}

}

void ShowBuildStatus()
{
	const ClingFileScripts::FStatus Status = ClingFileScripts::GetStatus();
	const auto DisplayValue = [](const FString& Value)
	{
		return Value.IsEmpty() ? LOCTEXT("NoValue", "None") : FText::FromString(Value);
	};
	FText BlueprintAssets = LOCTEXT("NoLoadedScriptClass", "No active script class.");
	TArray<FString> ClassPaths;
	TSet<FString> LoadedAssets;
	for (const ClingFileScripts::FSourceClass& Entry : Status.Classes)
	{
		ClassPaths.Add(Entry.ClassPath);
		if (const UClass* ScriptClass = FindObjectSafe<UClass>(nullptr, *Entry.ClassPath))
		{
			for (const FString& Path : FClingScriptBlueprintDependencies::ListLoadedAssetPaths(*ScriptClass))
			{
				LoadedAssets.Add(Path);
			}
		}
	}
	if (!ClassPaths.IsEmpty())
	{
		TArray<FString> Paths = LoadedAssets.Array();
		Paths.Sort();
		const int32 Total = Paths.Num();
		constexpr int32 MaxVisiblePaths = 10;
		if (Total > MaxVisiblePaths)
		{
			Paths.SetNum(MaxVisiblePaths, EAllowShrinking::No);
			BlueprintAssets = FText::Format(LOCTEXT("MoreBlueprintAssets", "{0}\nShowing {1} of {2} loaded assets."),
				FText::FromString(FString::Join(Paths, TEXT("\n"))), FText::AsNumber(MaxVisiblePaths), FText::AsNumber(Total));
		}
		else
		{
			BlueprintAssets = DisplayValue(FString::Join(Paths, TEXT("\n")));
		}
	}
	const auto& Latest = ClingFileScripts::GetLatestReflection();
	TArray<FString> Reflected;
	const auto AddType = [&](const TCHAR* Kind, const FString& DeclaredPath, const UStruct* Type)
	{
		Reflected.Add(FString::Printf(TEXT("%s   %s"), Kind, Type ? *Type->GetPathName() : *DeclaredPath));
	};
	for (const auto& Entry : Latest.Classes)
	{
		AddType(TEXT("UClass"), Entry.ClassPath, ClingFileScripts::FindLatestClass(Entry.ClassPath));
	}
	for (const auto& Entry : Latest.Structs)
	{
		AddType(TEXT("UScriptStruct"), Entry.ClassPath, ClingFileScripts::FindLatestStruct(Entry.ClassPath));
	}
	const FText Summary = FText::Format(LOCTEXT("StatusSummaryWithReflection",
		"Build state\n{0}\n\nActive generation for assets\n{1}\n\nCandidate generation\n{2}\n\nActive script classes for assets\n{3}"
		"\n\nLatest registered types ({7})\n{8}\n\nRebuilt actions\n{4}\n\nBuild log\n{5}\n\nLoaded Blueprint assets using the active classes\n{6}"),
		DisplayValue(Status.Phase), DisplayValue(Status.ActiveGeneration), DisplayValue(Status.CandidateGeneration),
		DisplayValue(FString::Join(ClassPaths, TEXT("\n"))), DisplayValue(Status.Affected), DisplayValue(Status.LogPath), BlueprintAssets,
		DisplayValue(Latest.Generation.Left(12)), DisplayValue(FString::Join(Reflected, TEXT("\n"))));
	const FText Message = FText::Format(LOCTEXT("StatusWithTiming", "{0}\n{1}   ·   {2}   ·   {3} ms\n\n{4}"),
		FText::FromString(Status.Message), FText::FromString(Status.DebugInfo), FText::FromString(Status.BuildStage),
		FMath::RoundToInt(Status.ElapsedMs), Summary);
	FMessageDialog::Open(EAppMsgType::Ok, Message, LOCTEXT("StatusTitle", "UECling Script Build Status"));
}

namespace
{
void OpenBuildLog()
{
	const FString BuildLogFile = ClingFileScripts::GetStatus().LogPath;
	FClingSourceAccessModule::EnsureFileOpenInIDE(BuildLogFile);
}

void OpenFirstDiagnostic()
{
	const ClingFileScripts::FStatus Status = ClingFileScripts::GetStatus();
	FClingSourceAccessModule::EnsureFileOpenInIDE(Status.DiagnosticFile, FMath::Max(1, Status.DiagnosticLine));
}

void CreateScriptChild(FAssetData Data)
{
	auto* BP = Cast<UClingScriptBlueprint>(Data.GetAsset());
	const bool bNative = BP && !BP->bNativeMethod && !BP->NativeScriptHeader.IsEmpty();
	UClass* Base = !BP ? nullptr : bNative ? BP->ParentClass.Get() : BP->GeneratedClass.Get();
	if (!BP || !UClingScriptBlueprintFactory::IsSupportedParent(Base) ||
		(bNative && FPaths::GetPath(BP->NativeScriptHeader) != ClingFileScripts::SourceDirectory() / TEXT("ScriptBlueprints")))
	{
		FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("ScriptParentNotReady",
			"Choose a compiled Script Blueprint with a managed C++ parent or an inline document."));
		return;
	}
	FString PackageName, Name;
	FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get()
		.CreateUniqueAssetName(BP->GetOutermost()->GetName(), TEXT("_Child"), PackageName, Name);
	auto* Factory = bNative ? UClingScriptBlueprintFactory::ForNativeSubclass(Base) : NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = Base;
	FModuleManager::LoadModuleChecked<FContentBrowserModule>("ContentBrowser").Get().CreateNewAsset(
		Name, FPackageName::GetLongPackagePath(PackageName), UClingScriptBlueprint::StaticClass(), Factory);
}

void AddScriptChildAction(FToolMenuSection& Section)
{
	const auto* Context = UContentBrowserAssetContextMenuContext::FindContextWithAssets(Section);
	if (!Context || !Context->bCanBeModified) return;
	const FAssetData* Data = Context->GetSingleSelectedAssetOfType(UClingScriptBlueprint::StaticClass());
	if (!Data) return;
	const bool bNative = !UClingScriptBlueprintFactory::IsScriptParentAsset(*Data);
	Section.AddMenuEntry("UEClingCreateChildScriptBlueprint",
		bNative ? LOCTEXT("NativeScriptChild", "Derive C++ Script Class") : LOCTEXT("ScriptChild", "Create Child Script Blueprint"),
		bNative ? LOCTEXT("NativeScriptChildTip", "Create a new C++ subclass and a configuration asset. The selected asset's default overrides and component tree stay with that asset.") :
			LOCTEXT("ScriptChildTip", "Create a C++ Script Blueprint derived from the selected script class."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateStatic(&CreateScriptChild, *Data)));
}

void RegisterMenu()
{
	FToolMenuOwnerScoped Owner(MenuOwner);
	UE::ContentBrowser::ExtendToolMenu_AssetContextMenu(UClingScriptBlueprint::StaticClass())
		->FindOrAddSection("GetAssetActions").AddDynamicEntry("UEClingScriptChild",
			FNewToolMenuSectionDelegate::CreateStatic(&AddScriptChildAction));
	UToolMenu* Menu = UToolMenus::Get()->ExtendMenu("LevelEditor.MainMenu.Tools");
	FToolMenuSection& Section = Menu->FindOrAddSection("UEClingScriptWorkspace", LOCTEXT("Section", "UECling"));
	Section.AddMenuEntry("UEClingOpenScriptWorkspace",
		LOCTEXT("OpenWorkspace", "Open Script Workspace"),
		LOCTEXT("OpenWorkspaceTip", "Set up and open this project's C++ script workspace."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateStatic(&OpenWorkspace)));
	ClingPcmNotifications::AddMenuEntry(Section);
	Section.AddMenuEntry("UEClingBuildScripts",
		LOCTEXT("BuildScripts", "Build Scripts"),
		LOCTEXT("BuildScriptsTip", "Build the project's saved C++ script files."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateStatic(&ClingFileScripts::RequestBuild)));
	Section.AddMenuEntry("UEClingReloadScriptSymbols",
		LOCTEXT("ReloadScriptSymbols", "Reload Scripts for Debugger"),
		LOCTEXT("ReloadScriptSymbolsTip", "After attaching Visual Studio, publish a new DLL and PDB from the saved scripts. Unchanged objects are reused."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateStatic(&ClingFileScripts::RequestDebugReload),
			FCanExecuteAction::CreateLambda([] { return ClingFileScripts::GetStatus().Phase == TEXT("active"); })));
	Section.AddMenuEntry("UEClingCompileTimeline",
		LOCTEXT("Timeline", "Compile Timeline"),
		LOCTEXT("TimelineTip", "Follow a running compile or inspect a previous build."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateStatic(&ClingCompileTimeline::Open)));
	Section.AddMenuEntry("UEClingScriptBuildStatus",
		LOCTEXT("BuildStatus", "Script Build Status"),
		LOCTEXT("BuildStatusTip", "See the current script build and the generation loaded in this Editor."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateStatic(&ShowBuildStatus)));
	Section.AddMenuEntry("UEClingOpenScriptBuildLog",
		LOCTEXT("OpenBuildLog", "Open Script Build Log"),
		LOCTEXT("OpenBuildLogTip", "Open the latest script build log in your source editor."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateStatic(&OpenBuildLog),
			FCanExecuteAction::CreateLambda([] { return FPaths::FileExists(ClingFileScripts::GetStatus().LogPath); })));
	Section.AddMenuEntry("UEClingOpenScriptDiagnostic",
		LOCTEXT("OpenDiagnostic", "Open First Script Diagnostic"),
		LOCTEXT("OpenDiagnosticTip", "Go to the first source location reported by the latest script build."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateStatic(&OpenFirstDiagnostic),
			FCanExecuteAction::CreateLambda([] { return FPaths::FileExists(ClingFileScripts::GetStatus().DiagnosticFile); })));
}
}

void Startup()
{
	ClingCompileTimeline::Startup();
	ClingPcmNotifications::Startup();
	MenuStartupHandle = UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateStatic(&RegisterMenu));
}

void Shutdown()
{
	ClingPcmNotifications::Shutdown();
	ClingCompileTimeline::Shutdown();
	if (MenuStartupHandle.IsValid())
	{
		UToolMenus::UnRegisterStartupCallback(MenuStartupHandle);
		MenuStartupHandle.Reset();
	}
	UToolMenus::UnregisterOwner(MenuOwner);
}
}

#undef LOCTEXT_NAMESPACE
