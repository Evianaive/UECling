#include "ClingNativePcm.h"
#include "ClingScriptCompileOptions.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "ClingInterpreterWorker.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingMethodSignature.h"
#include "ClingScriptArtifact.h"
#include "ClingSetting.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonSerializer.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"

namespace ClingNativePcm
{
namespace
{
FCriticalSection ImportLock;
TArray<FString> RejectedImports;

FString PluginPath(const TCHAR* Relative)
{
	const auto Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	return Plugin ? FPaths::ConvertRelativePathToFull(Plugin->GetBaseDir() / Relative) : FString();
}

}

bool UseFastDebugInfo()
{
	// Changing the debug format invalidates the PCM configuration. Keep it stable for this session.
	static const bool bFast = !FParse::Param(FCommandLine::Get(), TEXT("UEClingFullDebug")) &&
		(FParse::Param(FCommandLine::Get(), TEXT("UEClingFastDebug")) || GetDefault<UClingSetting>()->bFastScriptDebugInfo);
	return bFast;
}

void PreferTextFor(const FString& Identity)
{
	FScopeLock Lock(&ImportLock);
	RejectedImports.AddUnique(Identity);
	if (RejectedImports.Num() > 32) RejectedImports.RemoveAt(0);
}

// These are hints only. Never transmit an old function body to the module
// generator. The service independently parses and restricts every type.
static TArray<TSharedPtr<FJsonValue>> ContainerHints(const FClingMethodSource& Source)
{
	TArray<TSharedPtr<FJsonValue>> Hints;
	if (!Source.Edit || FParse::Param(FCommandLine::Get(), TEXT("UEClingNoTemplatePCM"))) return Hints;
	TSet<FString> Seen;
	for (const auto& Part : Source.Edit->Parts)
	{
		const FString Body = Source.Code.Mid(Part.Begin, Part.End - Part.Begin);
		if (Body.Contains(TEXT("GetTypeHash")) || Body.Contains(TEXT("template<")) ||
			Body.Contains(TEXT("template ")) || Body.Contains(TEXT("operator "))) return {};
		for (int32 I = 0; I + 5 < Body.Len(); ++I)
		{
			if (Body[I] != TCHAR('T') || (I && (FChar::IsAlnum(Body[I - 1]) || Body[I - 1] == TCHAR('_'))) ||
				(FCString::Strncmp(*Body + I, TEXT("TMap<"), 5) && FCString::Strncmp(*Body + I, TEXT("TSet<"), 5))) continue;
			int32 Depth = 1;
			FString Hint = Body.Mid(I, 5);
			for (int32 J = I + 5; J < Body.Len() && J - I < 128; ++J)
			{
				const TCHAR C = Body[J];
				if (FChar::IsWhitespace(C)) continue;
				if (C == TCHAR('<')) ++Depth;
				else if (C == TCHAR('>')) --Depth;
				else if (C != TCHAR(',') && !FChar::IsAlnum(C)) break;
				Hint.AppendChar(C);
				if (!Depth)
				{
					if (!Seen.Contains(Hint))
					{
						if (Hints.Num() == 8) return {};
						Seen.Add(Hint);
						Hints.Add(MakeShared<FJsonValueString>(Hint));
					}
					I = J;
					break;
				}
			}
		}
	}
	return Hints;
}

bool SameContainerHints(const FClingMethodSource& A, const FClingMethodSource& B)
{
	if (&A == &B) return true;
	const auto Left = ContainerHints(A);
	const auto Right = ContainerHints(B);
	if (Left.Num() != Right.Num()) return false;
	for (int32 I = 0; I < Left.Num(); ++I)
		if (!Left[I]->AsString().Equals(Right[I]->AsString(), ESearchCase::CaseSensitive)) return false;
	return true;
}

FString ScriptRequest(const FClingMethodSource* Source, const FEnvironment& Adopted, bool bTextImports)
{
	if (!Source) return {};
	// Avoid crossing the service boundary for simple classes compiled on top
	// of an already adopted file package. Its mandatory inputs cover these.
	TArray<FString> Lines;
	Source->NativeIncludes.ParseIntoArrayLines(Lines);
	if (!Lines.ContainsByPredicate([](FString Line)
	{
		Line.TrimStartAndEndInline();
		return !Line.IsEmpty() && Line != TEXT("#include <atomic>") && Line != TEXT("#include \"CoreMinimal.h\"") &&
			Line != TEXT("#include \"UObject/Object.h\"") && Line != TEXT("#include \"GameFramework/Actor.h\"");
	})) return {};

	const auto Request = MakeShared<FJsonObject>();
	Request->SetBoolField(TEXT("warm"), !bTextImports && !FParse::Param(FCommandLine::Get(), TEXT("UEClingNoScriptPCM")));
	{
		FScopeLock Lock(&ImportLock);
		if (!RejectedImports.IsEmpty())
		{
			TArray<TSharedPtr<FJsonValue>> Rejected;
			for (const auto& Id : RejectedImports) Rejected.Add(MakeShared<FJsonValueString>(Id));
			Request->SetArrayField(TEXT("rejected"), MoveTemp(Rejected));
		}
	}
	Request->SetStringField(TEXT("script_directory"), FPaths::ConvertRelativePathToFull(
		FPaths::ProjectDir() / ClingFileScripts::SourceDirectory()));
	Request->SetStringField(TEXT("includes"), Source->NativeIncludes);
	if (!bTextImports)
	{
		auto Hints = ContainerHints(*Source);
		if (!Hints.IsEmpty())
		{
			Request->SetArrayField(TEXT("containers"), MoveTemp(Hints));
			if (FClingScriptCompileOptions::Get().bPrepareContainers)
			{
				Request->SetBoolField(TEXT("warm_container_lifetime"), true);
			}
		}
	}
	TArray<TSharedPtr<FJsonValue>> Bases;
	for (const auto& C : Source->Classes)
	{
		if (C.BaseHeader.IsEmpty() || C.NativePath.IsEmpty()) continue;
		const auto Base = MakeShared<FJsonObject>();
		Base->SetStringField(TEXT("header"), C.BaseHeader);
		Base->SetStringField(TEXT("class"), C.NativePath);
		Bases.Add(MakeShared<FJsonValueObject>(Base));
	}
	Request->SetArrayField(TEXT("bases"), MoveTemp(Bases));
	auto Strings = [](const TArray<FString>& Values)
	{
		TArray<TSharedPtr<FJsonValue>> Items;
		for (const auto& V : Values) Items.Add(MakeShared<FJsonValueString>(V));
		return Items;
	};
	if (!Adopted.Identity.IsEmpty())
	{
		const auto File = MakeShared<FJsonObject>();
		File->SetStringField(TEXT("identity"), Adopted.Identity);
		File->SetArrayField(TEXT("pcm"), Strings(Adopted.Modules));
		File->SetArrayField(TEXT("arguments"), Strings(Adopted.Arguments));
		// File packages may omit libraries supplied by the interactive Worker.
		// Validate against the actual link inputs without changing the file package.
		File->SetArrayField(TEXT("libraries"), Strings(FClingInterpreterWorker::ResolveLinkLibraries(Adopted.Libraries)));
		Request->SetObjectField(TEXT("adopted"), File);
	}
	else if (!Adopted.ScriptHeaderArguments.IsEmpty())
	{
		// PreferNativePCM can still expose a live package's generated headers.
		Request->SetArrayField(TEXT("generated_arguments"), Strings(Adopted.ScriptHeaderArguments));
	}
	FString Json;
	FJsonSerializer::Serialize(Request, TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Json));
	return Json;
}

bool ExtendsFile(const FEnvironment& File, const FEnvironment& Candidate)
{
	// Preserve the adopted generation, in order. The only extra bindings
	// allowed here belong to the service's immutable SBP import map.
	if (Candidate.Modules.Num() < File.Modules.Num()) return false;
	for (int32 I = 0; I < Candidate.Modules.Num(); ++I)
	{
		if (I < File.Modules.Num())
		{
			if (Candidate.Modules[I] != File.Modules[I]) return false;
		}
		else if (!FPaths::GetBaseFilename(Candidate.Modules[I]).StartsWith(TEXT("UESBP"), ESearchCase::CaseSensitive))
			return false;
	}
	return true;
}

bool CanBuild(FString& Reason)
{
	if (FParse::Param(FCommandLine::Get(), TEXT("UEClingLegacyPCH")))
	{
		Reason = TEXT("Native Editor PCM disabled by -UEClingLegacyPCH.");
		return false;
	}
	if (!FPaths::IsProjectFilePathSet() || !FPaths::FileExists(PluginPath(TEXT("ModuleBuildInfos.json"))))
	{
		Reason = TEXT("No built project Editor target export. Build the C++ Editor target to enable native PCM.");
		return false;
	}
	Reason = TEXT("Native Editor PCM will be validated or built on demand. No file scripts required.");
	return true;
}

ESource SelectDefault(const FEnvironment& File, FString& Reason, bool bNativeReady)
{
	Reason.Reset();
	// Never mix the file package's map, import macros or libraries with a
	// different map. Its UEEngine can include far more headers than the cell needs.
	FString Why;
	const bool bPreferNative = FParse::Param(FCommandLine::Get(), TEXT("UEClingPreferNativePCM"));
	if (bPreferNative && (bNativeReady || CanBuild(Why)))
	{
		Reason = TEXT("Independent native Editor PCM requested by -UEClingPreferNativePCM.");
		return ESource::Native;
	}
	if (!File.Identity.IsEmpty())
	{
		FString Missing;
		if (IsUsable(File, Missing))
		{
			Reason = FString::Printf(TEXT("Using the file script environment (%d PCM files available)."), File.Modules.Num());
			return ESource::File;
		}
		Reason = TEXT("File script PCM environment is incomplete. ") + Missing + TEXT(" ");
	}
	if (bNativeReady) return ESource::Native;
	const bool bCanBuild = !bPreferNative && CanBuild(Why);
	Reason += Why;
	return bCanBuild ? ESource::Native : ESource::Profile;
}

bool IsUsable(const FEnvironment& Environment, FString& Reason, bool bNative)
{
	const TArray<FString>& Args = Environment.Arguments;
	if (Environment.Identity.IsEmpty() || Environment.Modules.IsEmpty() ||
		!Args.Contains(TEXT("-fno-implicit-modules")) || !Args.Contains(TEXT("-fno-implicit-module-maps")))
	{
		Reason = TEXT("Missing read-only module inputs.");
		return false;
	}
	if (FClingInterpreterWorker::MissingEditorModule(Args, &Reason)) return false;
	TSet<FString> Pins;
	TSet<FString> Names;
	for (const FString& Path : Environment.Modules)
	{
		FString Name = FPaths::GetBaseFilename(Path);
		int32 Dash;
		if (Name.FindChar(TEXT('-'), Dash)) Name.LeftInline(Dash);
		if (Name.IsEmpty() || Names.Contains(Name) || FPaths::IsRelative(Path) || !Path.EndsWith(TEXT(".pcm")) || !FPaths::FileExists(Path))
		{
			Reason = TEXT("Missing or invalid PCM file ") + Path;
			return false;
		}
		Names.Add(Name);
		Pins.Add(TEXT("-fmodule-file=") + Name + TEXT("=") + Path);
	}
	for (const FString& Arg : Args)
	{
		if (Arg.StartsWith(TEXT("-fimplicit-")) || Arg.StartsWith(TEXT("-fmodules-cache-path")) ||
			Arg.StartsWith(TEXT("-include-pch")) ||
			(Arg.StartsWith(TEXT("-fmodule-file")) && !Pins.Remove(Arg)))
		{
			Reason = TEXT("Unexpected PCM argument ") + Arg;
			return false;
		}
	}
	if (!Pins.IsEmpty())
	{
		Reason = TEXT("Unbound native modules.");
		return false;
	}
	TSet<FString> Libraries;
	for (const FString& File : Environment.Libraries)
	{
		if (FPaths::IsRelative(File) || !FPaths::FileExists(File))
		{
			Reason = TEXT("Missing Editor import library ") + File;
			return false;
		}
		Libraries.Add(FPaths::GetCleanFilename(File).ToLower());
	}
	// File environments may rely on the Worker's standard Editor imports.
	// The native service must explicitly resolve the complete surface itself.
	if (bNative)
	{
		for (const TCHAR* Module : FClingInterpreterWorker::GetEditorImports())
		{
			const FString File = FString::Printf(TEXT("UnrealEditor-%s.lib"), Module);
			if (!Libraries.Contains(File.ToLower()))
			{
				Reason = TEXT("Missing Editor import library ") + File;
				return false;
			}
		}
	}
	return true;
}
}
#endif
