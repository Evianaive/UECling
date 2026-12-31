// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#include "Asset/ClingScriptMCP.h"

#if PLATFORM_WINDOWS
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptCatalog.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/SClingScriptViews.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "BlueprintEditorSettings.h"
#include "ClingMethodBuild.h"
#include "ClingScriptBlueprint.h"
#include "Containers/Ticker.h"
#include "Dom/JsonObject.h"
#include "Editor.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Hash/Blake3.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/FileHelper.h"
#include "Misc/EngineVersion.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "ScopedTransaction.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "Windows/WindowsHWrapper.h"

namespace ClingScriptMCP
{
namespace
{
using FReplyObject = TSharedRef<FJsonObject>;
constexpr int32 MaxSource = 512 * 1024;
constexpr int32 MaxRequest = 4 * 1024 * 1024;

FReplyObject Failure(const TCHAR* Code, const FString& Message)
{
	auto Reply = MakeShared<FJsonObject>();
	Reply->SetStringField(TEXT("code"), Code);
	Reply->SetStringField(TEXT("message"), Message);
	return Reply;
}

FString Field(const FJsonObject& Object, const TCHAR* Name)
{
	FString Value;
	Object.TryGetStringField(Name, Value);
	return Value;
}

bool WriteJson(const FString& File, FReplyObject Value)
{
	FString Json;
	const FString Temp = File + TEXT(".tmp");
	return FJsonSerializer::Serialize(Value, TJsonWriterFactory<>::Create(&Json)) &&
		FFileHelper::SaveStringToFile(Json, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM) &&
		IFileManager::Get().Move(*File, *Temp, false);
}

// Inputs are package names, never filenames. Do not follow redirectors or
// accept object paths which could target another top-level asset.
bool ValidPackage(const FString& Package)
{
	return Package.StartsWith(TEXT("/Game/"), ESearchCase::CaseSensitive) && Package.Len() < NAME_SIZE / 2 &&
		FPackageName::IsValidLongPackageName(Package);
}

FAssetData Lookup(const FString& Package)
{
	const FSoftObjectPath Path(Package + TEXT(".") + FPackageName::GetShortName(Package));
	return FAssetRegistryModule::GetRegistry().GetAssetByObjectPath(Path);
}

UClingScriptBlueprint* FindScript(const FString& Package)
{
	if (!ValidPackage(Package)) return nullptr;
	const auto Data = Lookup(Package);
	if (Data.AssetClassPath != UClingScriptBlueprint::StaticClass()->GetClassPathName() ||
		!Data.PackageName.ToString().Equals(Package, ESearchCase::CaseSensitive)) return nullptr;
	auto* BP = Cast<UClingScriptBlueprint>(Data.GetAsset());
	return IsValid(BP) && BP->GetOutermost()->GetFName() == Data.PackageName && BP->IsAsset() && BP->bNativeMethod &&
		BP->NativeScriptHeader.IsEmpty() && BP->ParentClass && BP->GeneratedClass ? BP : nullptr;
}

FString Revision(const UClingScriptBlueprint& BP)
{
	// The accepted revision alone does not change while someone is typing.
	const FString Value = BP.GetPathName() + TEXT("\n") + GetPathNameSafe(BP.ParentClass.Get()) + TEXT("\n") +
		BP.MethodRevision.ToString() + (BP.bHasMethodDraft ? TEXT("\ndraft\n") : TEXT("\naccepted\n")) +
		FClingScriptDocument::Read(BP);
	return LexToString(FBlake3::HashBuffer(*Value, uint64(Value.Len()) * sizeof(TCHAR)));
}

FReplyObject Describe(const UClingScriptBlueprint& BP, bool bSource = false)
{
	auto Out = MakeShared<FJsonObject>();
	const FString Package = BP.GetOutermost()->GetName();
	Out->SetStringField(TEXT("asset"), Package);
	Out->SetStringField(TEXT("class_path"), GetPathNameSafe(BP.GeneratedClass.Get()));
	Out->SetStringField(TEXT("parent_class"), GetPathNameSafe(BP.ParentClass.Get()));
	Out->SetStringField(TEXT("type"), FString(BP.ParentClass->GetPrefixCPP()) + BP.GetName());
	Out->SetStringField(TEXT("include"), TEXT("ScriptBlueprint") + Package + TEXT(".h"));
	Out->SetStringField(TEXT("revision"), Revision(BP));
	Out->SetStringField(TEXT("accepted_revision"), BP.MethodRevision.ToString(EGuidFormats::Digits));
	Out->SetBoolField(TEXT("has_draft"), BP.bHasMethodDraft);
	Out->SetBoolField(TEXT("has_live_binding"), BP.HasCompiledMethod());
	Out->SetBoolField(TEXT("dirty"), BP.GetOutermost()->IsDirty());
	if (bSource)
	{
		Out->SetStringField(TEXT("source"), FClingScriptDocument::Read(BP));
		if (BP.bHasMethodDraft) Out->SetStringField(TEXT("accepted_source"), BP.MethodDocument);
		auto References = MakeShared<FJsonObject>();
		for (const auto& Ref : BP.ScriptAssets) References->SetStringField(Ref.Key.ToString(), Ref.Value.Target.ToString());
		Out->SetObjectField(TEXT("asset_references"), References);
		TSharedPtr<FJsonObject> API;
		if (!BP.PublishedScriptAPI.IsEmpty() && FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(BP.PublishedScriptAPI), API) && API)
			Out->SetObjectField(TEXT("accepted_api"), API);
	}
	return Out;
}

FReplyObject ListScripts(const FJsonObject& Args)
{
	FString Folder = Field(Args, TEXT("folder"));
	if (Folder.IsEmpty()) Folder = TEXT("/Game");
	if (Folder != TEXT("/Game") && (!Folder.StartsWith(TEXT("/Game/")) ||
		Folder.Len() >= NAME_SIZE || !FPackageName::IsValidLongPackageName(Folder)))
		return Failure(TEXT("invalid_folder"), TEXT("Choose a folder under /Game."));
	auto& Registry = FAssetRegistryModule::GetRegistry();
	FARFilter Filter;
	Filter.ClassPaths.Add(UClingScriptBlueprint::StaticClass()->GetClassPathName());
	Filter.PackagePaths.Add(FName(*Folder));
	Filter.bRecursivePaths = true;
	TArray<FAssetData> Scripts;
	Registry.GetAssets(Filter, Scripts);
	const FString After = Field(Args, TEXT("after"));
	if (!After.IsEmpty() && !ValidPackage(After)) return Failure(TEXT("invalid_cursor"), TEXT("Use the previous next_after value."));
	const FName Cursor(*After);
	Scripts.Sort([](const FAssetData& A, const FAssetData& B) { return A.PackageName.LexicalLess(B.PackageName); });
	auto Out = MakeShared<FJsonObject>();
	TArray<TSharedPtr<FJsonValue>> Entries;
	FString Last;
	for (const auto& Data : Scripts)
	{
		const FString Path = Data.PackageName.ToString();
		if (!After.IsEmpty() && !Cursor.LexicalLess(Data.PackageName)) continue;
		if (!UClingScriptBlueprintFactory::IsScriptParentAsset(Data)) continue;
		if (Entries.Num() >= 100)
		{
			Out->SetStringField(TEXT("next_after"), Last);
			break;
		}
		Entries.Add(MakeShared<FJsonValueString>(Path));
		Last = Path;
	}
	Out->SetArrayField(TEXT("assets"), Entries);
	Out->SetBoolField(TEXT("discovering"), Registry.IsLoadingAssets());
	return Out;
}

FReplyObject CreateScript(const FString& Package, const FString& ParentPath)
{
	if (!ClingScriptMethodEditor::IsMemberName(FPackageName::GetShortName(Package)))
		return Failure(TEXT("invalid_name"), TEXT("Choose an asset name usable as a public C++ identifier."));
	if (FindPackage(nullptr, *Package) || FPackageName::DoesPackageExist(Package) || Lookup(Package).IsValid())
		return Failure(TEXT("already_exists"), TEXT("Choose a new package name."));
	UClass* Parent = nullptr;
	if (ParentPath.StartsWith(TEXT("/Script/")) && ParentPath.Len() < NAME_SIZE &&
		FPackageName::IsValidObjectPath(ParentPath) && FSoftObjectPath(ParentPath).IsAsset())
		Parent = FindObject<UClass>(nullptr, *ParentPath);
	else if (auto* BP = FindScript(ParentPath))
		Parent = BP->GeneratedClass;
	FString Header;
	if (!Parent || !UClingScriptBlueprintFactory::IsSupportedParent(Parent) ||
		!UClingScriptBlueprintFactory::ResolveNativeHeader(*Parent, Header) || !Header.IsEmpty())
		return Failure(TEXT("invalid_parent"), TEXT("Choose a compatible loaded native class or an inline Script Blueprint package."));
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = Parent;
	auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		CreatePackage(*Package), FName(*FPackageName::GetShortName(Package)), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
	if (!BP || !BP->bNativeMethod) return Failure(TEXT("creation_failed"), TEXT("The Script Blueprint factory could not create this class."));
	FAssetRegistryModule::AssetCreated(BP);
	BP->MarkPackageDirty();
	FClingScriptCatalog::Invalidate();
	return Describe(*BP, true);
}

bool CanPublish(const UClingScriptBlueprint& BP)
{
	return GEditor && !GEditor->PlayWorld && !BP.bBeingCompiled && SClingScriptViews::CanApplyExternalEdit(BP);
}

bool BuildScript(UClingScriptBlueprint& BP, FClingMethodBuild& Build, FString& Error)
{
	// Save is an explicit tool. Do not let the local Blueprint toolbar
	// preference turn a compile request into an implicit save.
	auto* SettingsClass = FindObject<UClass>(nullptr, TEXT("/Script/BlueprintGraph.BlueprintEditorSettings"));
	if (!SettingsClass)
	{
		Error = TEXT("Blueprint editor settings are unavailable.");
		return false;
	}
	auto* Settings = static_cast<UBlueprintEditorSettings*>(SettingsClass->GetDefaultObject());
	TGuardValue<TEnumAsByte<ESaveOnCompile>> NoSave(Settings->SaveOnCompile, SoC_Never);
	return FClingScriptDocument::Compile(BP, Error, &Build);
}

struct FJob
{
	explicit FJob(UClingScriptBlueprint& BP)
		: Asset(&BP), Package(BP.GetOutermost()->GetName()), Input(Revision(BP)), Build(BP.GetPathName()) {}
	bool IsCurrent() const
	{
		const auto* BP = Asset.Get();
		return IsValid(BP) && CanPublish(*BP) && Input == Revision(*BP);
	}
	TStrongObjectPtr<UClingScriptBlueprint> Asset;
	FString Package, Input;
	FClingMethodBuild Build;
};

class FSession
{
public:
	bool Start(bool bAllowWrites)
	{
		const FString Local = FPlatformProcess::UserSettingsDir();
		if (Local.IsEmpty() || !FPaths::IsProjectFilePathSet()) return false;
		bWritable = bAllowWrites;
		Instance = FGuid::NewGuid().ToString(EGuidFormats::Digits);
		Directory = Local / TEXT("UECling/ScriptBlueprintMCP");
		if (!IFileManager::Get().MakeDirectory(*Directory, true)) return false;
		auto Metadata = MakeShared<FJsonObject>();
		Metadata->SetStringField(TEXT("instance_id"), Instance);
		Metadata->SetStringField(TEXT("timeline_session"), FClingCompileTrace::Session());
		Metadata->SetNumberField(TEXT("pid"), FPlatformProcess::GetCurrentProcessId());
		Metadata->SetStringField(TEXT("project"), FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath()));
		Metadata->SetStringField(TEXT("engine"), FEngineVersion::Current().ToString());
		Metadata->SetBoolField(TEXT("writable"), bWritable);
		// The session marker follows the Editor process even when a headless
		// automation run exits without executing the module shutdown callbacks.
		const FString Path = Directory / (Instance + TEXT(".session"));
		if (!WriteJson(Path, Metadata)) return false;
		Marker = ::CreateFileW(*Path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
		if (Marker != INVALID_HANDLE_VALUE) return true;
		IFileManager::Get().Delete(*Path);
		return false;
	}

	~FSession()
	{
		if (Marker != INVALID_HANDLE_VALUE) ::CloseHandle(Marker);
	}

	bool IsCompiling(const UClingScriptBlueprint& BP) const { return Job && Job->Asset.Get() == &BP; }

	void Tick()
	{
		if (!GEditor || !GIsRunning || GIsInitialLoad || IsEngineExitRequested() ||
			UE::IsSavingPackage() || IsGarbageCollecting() || GIsTransacting) return;
		if (Job)
		{
			if (Job->Build.Poll(!Job->IsCurrent()))
			{
				if (Job->Build.WasCancelled() || !Job->IsCurrent())
					Finish(TEXT("superseded"), TEXT("Inputs or editor state changed. Read the current draft before retrying."));
				else
				{
					FString Error;
					const bool bApplied = BuildScript(*Job->Asset, Job->Build, Error);
					Finish(bApplied ? TEXT("succeeded") : TEXT("failed"), Error);
				}
			}
		}

		// Atomic, per-user files. Process at most one request per tick. Nothing
		// in the project directory or on a network port is treated as a command.
		auto& Files = IFileManager::Get();
		TArray<FString> Names;
		const FString Prefix = Instance + TEXT(".");
		Files.FindFiles(Names, *(Directory / (Prefix + TEXT("*.request"))), true, false);
		for (const auto& Name : Names)
		{
			FGuid Id;
			if (!Name.StartsWith(Prefix) || !FGuid::ParseExact(FPaths::GetBaseFilename(Name).Mid(Prefix.Len()), EGuidFormats::Digits, Id)) continue;
			const FString Stem = Id.ToString(EGuidFormats::Digits);
			const FString File = Directory / Name;
			const int64 Size = Files.FileSize(*File);
			FString Text;
			if (Size > 0 && Size <= MaxRequest && !FFileHelper::LoadFileToString(Text, *File)) continue;
			// If the client withdrew the request, it must not be applied.
			if (!Files.Move(*(File + TEXT(".active")), *File, false, false, false, true)) continue;
			Files.Delete(*(File + TEXT(".active")));
			TSharedPtr<FJsonObject> Request;
			const TSharedPtr<FJsonObject>* Args = nullptr;
			double Deadline = 0;
			const bool bValid = !Text.IsEmpty() && FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Request) && Request &&
				Field(*Request, TEXT("id")) == Stem && Field(*Request, TEXT("instance_id")) == Instance &&
				Request->TryGetNumberField(TEXT("deadline"), Deadline) && Deadline >= FDateTime::UtcNow().ToUnixTimestamp() &&
				Request->TryGetObjectField(TEXT("arguments"), Args) && Args && Args->IsValid();
			auto Result = bValid ? Execute(Field(*Request, TEXT("tool")), **Args) :
				Failure(TEXT("invalid_request"), TEXT("Mismatched, invalid or expired editor request."));
			Result->SetStringField(TEXT("instance_id"), Instance);
			Result->SetStringField(TEXT("request_id"), Stem);
			if (!WriteJson(Directory / (Prefix + Stem + TEXT(".response")), Result))
				UE_LOG(LogTemp, Warning, TEXT("UECling MCP failed to write response %s"), *Stem);
			break;
		}
	}

private:
	HANDLE Marker = INVALID_HANDLE_VALUE;
	FString Directory, Instance;
	bool bWritable = false;
	TUniquePtr<FJob> Job;
	TArray<FReplyObject> Recent;

	FReplyObject Progress()
	{
		auto Reply = MakeShared<FJsonObject>();
		Reply->SetStringField(TEXT("asset"), Job->Package);
		Reply->SetStringField(TEXT("job_id"), Job->Build.Trace.GetId());
		Reply->SetStringField(TEXT("state"), TEXT("running"));
		return Reply;
	}

	FReplyObject Finish(const FString& State, const FString& Error)
	{
		auto Result = Progress();
		Result->SetStringField(TEXT("state"), State);
		Result->SetStringField(TEXT("diagnostics"), Error.Left(32768));
		if (State != TEXT("succeeded")) Job->Build.Trace.Finish(State);
		if (Job->Asset.IsValid() && IsValid(Job->Asset.Get()))
		{
			auto& BP = *Job->Asset;
			Result->SetObjectField(TEXT("document"), Describe(BP));
			if (State != TEXT("superseded")) SClingScriptViews::NotifyExternalEdit(BP, true, Error);
		}
		Job.Reset();
		if (Recent.Num() == 32) Recent.RemoveAt(0);
		Recent.Add(Result);
		return Result;
	}

	FReplyObject Execute(const FString& Tool, const FJsonObject& Args)
	{
		if (Tool == TEXT("sbp_list")) return ListScripts(Args);
		if (Tool == TEXT("sbp_job"))
		{
			const FString Id = Field(Args, TEXT("job_id"));
			if (Job && Id == Job->Build.Trace.GetId()) return Progress();
			for (const auto& Entry : Recent)
				if (Field(*Entry, TEXT("job_id")) == Id) return Entry;
			return Failure(TEXT("unknown_job"), TEXT("Job is not in this Editor session's recent history."));
		}

		const FString Package = Field(Args, TEXT("asset"));
		if (!ValidPackage(Package)) return Failure(TEXT("invalid_asset"), TEXT("Use a Script Blueprint package such as /Game/Combat/BP_Weapon."));
		const bool bRead = Tool == TEXT("sbp_read");
		if (!bRead)
		{
			if (!bWritable) return Failure(TEXT("read_only"), TEXT("Enable UECling.MCP write in the target editor first."));
			if (Job || GEditor->PlayWorld || GEditor->IsTransactionActive())
				return Failure(TEXT("busy"), TEXT("Finish the active compile, edit or PIE session first."));
		}
		if (Tool == TEXT("sbp_create")) return CreateScript(Package, Field(Args, TEXT("parent")));
		TStrongObjectPtr<UClingScriptBlueprint> Script(FindScript(Package));
		if (!Script) return Failure(TEXT("not_inline_script"), TEXT("No embedded Script Blueprint at that exact asset path."));
		auto& BP = *Script;
		if (bRead)
		{
			auto Info = Describe(BP, true);
			if (IsCompiling(BP)) Info->SetStringField(TEXT("pending_job_id"), Job->Build.Trace.GetId());
			return Info;
		}
		if (!CanPublish(BP)) return Failure(TEXT("busy"), TEXT("Apply or cancel any pending editor form or compile first."));
		if (!Revision(BP).Equals(Field(Args, TEXT("expected_revision")), ESearchCase::CaseSensitive))
			return Failure(TEXT("stale_revision"), TEXT("The asset changed. Read it and reconcile your changes before retrying."));

		if (Tool == TEXT("sbp_write_draft"))
		{
			FString Source;
			if (!Args.TryGetStringField(TEXT("source"), Source) || Source.Len() > MaxSource ||
				FCString::Strlen(*Source) != Source.Len())
				return Failure(TEXT("invalid_source"), TEXT("Expected C++ source up to 524288 characters with no null bytes."));
			Source.ReplaceInline(TEXT("\r\n"), TEXT("\n"));
			bool bIncludes = false;
			Args.TryGetBoolField(TEXT("auto_include"), bIncludes);
			ClingTypedScriptAssets::FIncludeEdit Includes;
			if (bIncludes)
			{
				FClingScriptCatalog Catalog;
				Catalog.Refresh(BP, true);
				Includes = Catalog.Includes({}, Source);
				if (!Includes.Insert.IsEmpty()) Source.InsertAt(Includes.Offset, Includes.Insert);
			}
			FScopedTransaction Edit(INVTEXT("Edit Script Blueprint draft from MCP"));
			FClingScriptDocument::SetDraft(BP, Source);
			SClingScriptViews::NotifyExternalEdit(BP);
			auto Result = Describe(BP, true);
			Result->SetStringField(TEXT("inserted_includes"), Includes.Insert);
			Result->SetStringField(TEXT("ambiguous_type"), Includes.Ambiguous);
			return Result;
		}
		if (Tool == TEXT("sbp_discard_draft"))
		{
			FScopedTransaction Edit(INVTEXT("Discard Script Blueprint draft from MCP"));
			FClingScriptDocument::DiscardDraft(BP);
			SClingScriptViews::NotifyExternalEdit(BP);
			return Describe(BP, true);
		}
		if (Tool == TEXT("sbp_compile"))
		{
			Job = MakeUnique<FJob>(BP);
			FString Error;
			if (!BuildScript(BP, Job->Build, Error)) return Finish(TEXT("failed"), Error);
			return Job->Build.HasStarted() ? Progress() : Finish(TEXT("succeeded"), {});
		}
		if (Tool == TEXT("sbp_save"))
		{
			if (BP.bHasMethodDraft || !BP.HasCompiledMethod() || BP.Status == BS_Error)
				return Failure(TEXT("unpublished"), TEXT("Compile the current source successfully before saving."));
			UPackage* Outer = BP.GetOutermost();
			const FString File = FPackageName::LongPackageNameToFilename(Package, FPackageName::GetAssetPackageExtension());
			FSavePackageArgs Save;
			Save.TopLevelFlags = RF_Public | RF_Standalone;
			Save.SaveFlags = SAVE_NoError;
			if (!UPackage::SavePackage(Outer, &BP, *File, Save))
				return Failure(TEXT("save_failed"), TEXT("Could not save the requested package. Check file permissions and source control."));
			return Describe(BP);
		}
		return Failure(TEXT("unknown_tool"), TEXT("Unsupported Script Blueprint operation."));
	}
};

TUniquePtr<FSession> Active;
TUniquePtr<FAutoConsoleCommand> Command;
FTSTicker::FDelegateHandle Ticker;
FDelegateHandle PreExit;
bool bInTick = false;

void Stop()
{
	FTSTicker::RemoveTicker(Ticker);
	Ticker.Reset();
	Active.Reset();
}

void Configure(const TArray<FString>& Args)
{
	if (bInTick || !IsInGameThread() || IsEngineExitRequested()) return;
	const FString Mode = Args.Num() == 1 ? Args[0].ToLower() : FString();
	if (Mode != TEXT("read") && Mode != TEXT("write") && Mode != TEXT("off"))
	{
		UE_LOG(LogTemp, Display, TEXT("UECling.MCP read | write | off (current: %s)"), Active ? TEXT("on") : TEXT("off"));
		return;
	}
	Stop();
	if (Mode != TEXT("off"))
	{
		auto Session = MakeUnique<FSession>();
		if (!Session->Start(Mode == TEXT("write")))
		{
			UE_LOG(LogTemp, Warning, TEXT("Could not start the UECling Script Blueprint MCP session."));
			return;
		}
		Active = MoveTemp(Session);
		Ticker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float)
		{
			if (Active && !bInTick)
			{
				TGuardValue<bool> Guard(bInTick, true);
				Active->Tick();
			}
			return true;
		}), 0.075f);
	}
	UE_LOG(LogTemp, Display, TEXT("UECling Script Blueprint MCP mode=%s"), *Mode);
}
}

bool IsCompiling(const UClingScriptBlueprint& BP)
{
	return Active && Active->IsCompiling(BP);
}

void Startup()
{
	if (IsRunningCommandlet() || !GIsEditor) return;
	PreExit = FCoreDelegates::OnEnginePreExit.AddStatic(&Stop);
	Command = MakeUnique<FAutoConsoleCommand>(TEXT("UECling.MCP"),
		TEXT("Script Blueprint MCP for this Editor session. read | write | off. Enable write only for trusted local agents."),
		FConsoleCommandWithArgsDelegate::CreateStatic(&Configure));
	if (FParse::Param(FCommandLine::Get(), TEXT("UEClingMCPWrite"))) Configure({TEXT("write")});
	else if (FParse::Param(FCommandLine::Get(), TEXT("UEClingMCP"))) Configure({TEXT("read")});
}

void Shutdown()
{
	FCoreDelegates::OnEnginePreExit.Remove(PreExit);
	Command.Reset();
	Stop();
}
}
#endif
