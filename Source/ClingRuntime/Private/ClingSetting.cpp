// Fill out your copyright notice in the Description page of Project Settings.


#include "ClingSetting.h"
#include "ClingCompileTrace.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingRuntime.h"
#include "ClingInterpreterWorker.h"

#include <CppInterOp/CppInterOp.h>

#include "JsonObjectConverter.h"
#include "ClingLog/ClingLog.h"
#include "HAL/FileManagerGeneric.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/PreprocessorHelpers.h"
#include "Hash/Blake3.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManifest.h"
#include "PluginDescriptor.h"
#include "ClingCompileSetting.h"
#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#endif

namespace
{
bool NormalizeScriptFolder(FString& Path)
{
	Path.TrimStartAndEndInline();
	Path.ReplaceInline(TEXT("\\"), TEXT("/"));
	Path.RemoveFromEnd(TEXT("/"));
	if (Path.IsEmpty() || !FPaths::IsRelative(Path) || Path.Contains(TEXT(":")) ||
		Path.Contains(TEXT("\"")) || !FPaths::ValidatePath(Path)) return false;
	TArray<FString> Parts;
	Path.ParseIntoArray(Parts, TEXT("/"), false);
	for (const FString& Part : Parts)
	{
		if (Part.IsEmpty() || Part.EndsWith(TEXT(".")) || Part.EndsWith(TEXT(" "))) return false;
	}
	// Prevent collecting the plugin's own generated inputs and build cache.
	return !Parts.IsEmpty() && Parts[0] != TEXT("Saved") && Parts[0] != TEXT("Intermediate") && Parts[0] != TEXT("Binaries");
}
}

const FString& ClingFileScripts::SourceDirectory()
{
	static const FString Directory = []
	{
		FString Value = GetDefault<UClingSetting>()->ScriptSourceDirectory;
		if (!NormalizeScriptFolder(Value))
		{
			UE_LOG(LogCling, Warning, TEXT("Invalid project-relative Script Source Directory '%s'. Using Scripts."), *Value);
			return FString(TEXT("Scripts"));
		}
		return Value;
	}();
	return Directory;
}

FString GetPluginDir()
{
	static FString PluginDir = FPaths::ConvertRelativePathToFull(IPluginManager::Get().FindPlugin(UE_PLUGIN_NAME)->GetBaseDir());
	return PluginDir;
}

namespace
{
FString GetPCHOutputDirectory()
{
	if (IPluginManager::Get().FindPlugin(UE_PLUGIN_NAME)->GetDescriptor().bInstalled)
	{
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/PCH"));
	}
	return GetPluginDir();
}

// Notebook, Script Blueprint and the optional fragment editor read the
// exports directly, without going through the file script build service.
FString MovedEngineRoot(const UClingSetting& Settings)
{
#if WITH_EDITOR && PLATFORM_WINDOWS
	FString Active = FPaths::ConvertRelativePathToFull(FPaths::EngineDir());
	FPaths::NormalizeDirectoryName(Active);
	FString Missing;
	auto Consider = [&](FString Path, const TCHAR* Suffix)
	{
		FPaths::NormalizeDirectoryName(Path);
		if (Path.RemoveFromEnd(Suffix) && Path.EndsWith(TEXT("/Engine")) && !FPaths::IsRelative(Path) &&
			!Path.Contains(TEXT("/../")) && !Path.Equals(Active, ESearchCase::IgnoreCase) && !FPaths::DirectoryExists(Path))
		{
			Missing = MoveTemp(Path);
		}
	};
	if (const auto* Core = Settings.ModuleBuildInfos.Find(TEXT("Core")))
	{
		Consider(Core->Directory, TEXT("/Source/Runtime/Core"));
	}
	if (Missing.IsEmpty())
	{
		for (const auto& Path : Settings.GeneratedHeaderIncludePaths)
		{
			if (Path.Contains(TEXT("CoreUObject")))
				Consider(Path, TEXT("/Intermediate/Build/Win64/UnrealEditor/Inc/CoreUObject/UHT"));
		}
	}
	if (Missing.IsEmpty()) return {};

	FString Id;
	for (const FString& Root : {Active, FPaths::ProjectDir(), GetPluginDir()})
	{
		FModuleManifest Manifest;
		if (!FModuleManifest::TryRead(Root / TEXT("Binaries/Win64/UnrealEditor.modules"), Manifest) ||
			Manifest.BuildId.IsEmpty() || (!Id.IsEmpty() && Id != Manifest.BuildId))
		{
			UE_LOG(LogCling, Warning, TEXT("Cannot verify BuildId for moved engine %s. Rebuild the Editor target locally."), *Missing);
			return {};
		}
		Id = Manifest.BuildId;
	}
	UE_LOG(LogCling, Display, TEXT("Using local headers for moved engine %s -> %s (BuildId %s)"), *Missing, *Active, *Id);
	return Missing + TEXT("/");
#else
	return {};
#endif
}

bool ResolveCompilePath(const FString& Path, const FString& MovedRoot, FString& Resolved)
{
	FString Relative = Path;
	if (!MovedRoot.IsEmpty())
	{
		FPaths::NormalizeFilename(Relative);
		if (Relative.RemoveFromStart(MovedRoot, ESearchCase::IgnoreCase))
		{
			Relative = TEXT("$(EngineDir)/") + Relative;
		}
	}
	FString Root;
	if (Relative.RemoveFromStart(TEXT("$(EngineDir)/")))
	{
		Root = FPaths::ConvertRelativePathToFull(FPaths::EngineDir());
	}
	else if (Relative.RemoveFromStart(TEXT("$(PluginDir)/")))
	{
		Root = GetPluginDir();
	}
	else
	{
		Resolved = Path;
		return !Resolved.IsEmpty();
	}

	if (Relative.IsEmpty())
	{
		Resolved = Root;
		return true;
	}
	Resolved = Root / Relative;
	FPaths::NormalizeFilename(Resolved);
	if (!FPaths::IsRelative(Relative) || !FPaths::CollapseRelativeDirectories(Resolved) || !FPaths::IsUnderDirectory(Resolved, Root))
	{
		UE_LOG(LogCling, Error, TEXT("Invalid portable compile path: %s"), *Path);
		return false;
	}
	return true;
}
}

FString FClingPCHProfile::GetPCHHeaderPath(bool bForNativeArtifact) const
{
	return GetPCHOutputDirectory() / FString::Printf(TEXT("ClingPCH_%s%s.h"), *ProfileName.ToString(),
		bForNativeArtifact ? TEXT("_Artifact") : TEXT(""));
}

FString FClingPCHProfile::GetPCHBinaryPath(bool bForNativeArtifact) const
{
	return GetPCHHeaderPath(bForNativeArtifact) + TEXT(".pch");
}

FString FClingPCHProfile::GetRspFilePath(bool bForNativeArtifact) const
{
	return GetPCHOutputDirectory() / FString::Printf(TEXT("ClingIncludePaths_%s%s.rsp"), *ProfileName.ToString(),
		bForNativeArtifact ? TEXT("_Artifact") : TEXT(""));
}

UClingSetting::UClingSetting()
{
	CategoryName = TEXT("Plugins");
	SectionName = TEXT("Cling");
	
	FString Path = GetPluginDir()/TEXT("Source/ClingScript");
	PathForLambdaScriptCompile.Path = Path/TEXT("Private/LambdaScript");
	PathForFunctionLibrarySync.Path = Path/TEXT("Private/FunctionLibrary");

	// Initialize default PCH profile
	DefaultPCHProfile.ProfileName = TEXT("Default");
	DefaultPCHProfile.bEnabled = true;
	DefaultPCHProfile.bPrecompileSlateHeaders = true;
}

FName UClingSetting::GetCategoryName() const
{
	return Super::GetCategoryName();
}

FName UClingSetting::GetContainerName() const
{
	return Super::GetContainerName();
}

FName UClingSetting::GetSectionName() const
{
	return Super::GetSectionName();
}

#if WITH_EDITOR
void UClingSetting::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	if (!FModuleManager::Get().IsModuleLoaded(TEXT("ClingRuntime")))
	{
		return;
	}

	const FName MemberName = PropertyChangedEvent.GetMemberPropertyName();
	if (MemberName == GET_MEMBER_NAME_CHECKED(UClingSetting, ScriptSourceDirectory))
	{
		if (!NormalizeScriptFolder(ScriptSourceDirectory))
		{
			UE_LOG(LogCling, Warning, TEXT("Choose a project-relative source folder outside build output directories."));
			ScriptSourceDirectory = ClingFileScripts::SourceDirectory();
		}
	}
	else if (MemberName == GET_MEMBER_NAME_CHECKED(UClingSetting, bLazyModuleHeaderLookup))
	{
		if (!ClingFileScripts::GetStatus().JobId.IsEmpty() &&
			!FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json")))
		{
			ClingFileScripts::RequestBuild();
		}
	}
	else if (MemberName == GET_MEMBER_NAME_CHECKED(UClingSetting, DefaultPCHProfile))
	{
		const bool bRenamed = PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(FClingPCHProfile, ProfileName);
		FClingRuntimeModule::Get().InvalidatePCHProfile(bRenamed ? NAME_None : DefaultPCHProfile.ProfileName);
	}
	else if (MemberName == GET_MEMBER_NAME_CHECKED(UClingSetting, PCHProfiles))
	{
		const int32 Index = PropertyChangedEvent.GetArrayIndex(MemberName.ToString());
		const FName PropertyName = PropertyChangedEvent.GetPropertyName();
		const bool bProfileEdited = PCHProfiles.IsValidIndex(Index) && PropertyName != MemberName
			&& PropertyName != GET_MEMBER_NAME_CHECKED(FClingPCHProfile, ProfileName);
		FClingRuntimeModule::Get().InvalidatePCHProfile(bProfileEdited ? PCHProfiles[Index].ProfileName : NAME_None);
	}
}
#endif

FString UClingSetting::GetGlobalBuildDefinsPath()
{
	return GetPluginDir()/TEXT("Source")/TEXT("BuildGlobalDefines.h");
}

const FClingPCHProfile& UClingSetting::GetProfile(FName ProfileName) const
{
	// Search in additional profiles
	for (const FClingPCHProfile& Profile : PCHProfiles)
	{
		if (Profile.ProfileName == ProfileName)
		{
			return Profile;
		}
	}
	
	// Fallback to default profile if not found
	return DefaultPCHProfile;
}

void UClingSetting::RefreshIncludePaths()
{
	SCOPED_NAMED_EVENT(RefreshIncludePaths, FColor::Red)
	UE_LOG(LogTemp,Log,TEXT("Begin Refresh IncludePaths"))
	RefreshModuleIncludePaths();
	RefreshGeneratedHeaderIncludePaths();
}

template<typename T>
void AppendCompileArgs(T& InOutCompileArgs)
{
	// Common compile arguments that should be applied to both TArray<FString> and TArray<const char*>
	static const char* CommonArgs[] = {
		"-std=c++20",
		"-march=native", 
		"-Wno-invalid-constexpr",
		"-Wno-inconsistent-missing-override",
		"-Wno-invalid-offsetof",
		"-Wno-deprecated-enum-enum-conversion",
		"-Wno-switch",
		"-Wno-tautological-undefined-compare",
		"-Wno-gnu-string-literal-operator-template",
		"-Wno-unused-value",
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 9
		"-Wno-missing-template-arg-list-after-template-kw",
#endif
		
		"-fms-compatibility", "-fms-extensions",
#if PLATFORM_WINDOWS && defined(_DLL) && !defined(_DEBUG)
		// Native cells link the release DLL runtime. Its headers must see _MT
		// and _DLL when building the PCH as well as when consuming it.
		"-fms-runtime-lib=dll",
#endif
#if defined(UECLING_WIN64_STRUCT_MEMBER_ALIGNMENT)
		// Keep the legacy PCH and its consumers on the same ABI as this Editor.
		"-fpack-struct=" UE_STRINGIZE(UECLING_WIN64_STRUCT_MEMBER_ALIGNMENT),
#endif
#if PLATFORM_WINDOWS && defined(_DISABLE_EXTENDED_ALIGNED_STORAGE)
		"-D_DISABLE_EXTENDED_ALIGNED_STORAGE=" UE_STRINGIZE(_DISABLE_EXTENDED_ALIGNED_STORAGE),
#elif PLATFORM_WINDOWS && defined(_ENABLE_EXTENDED_ALIGNED_STORAGE)
		"-D_ENABLE_EXTENDED_ALIGNED_STORAGE=" UE_STRINGIZE(_ENABLE_EXTENDED_ALIGNED_STORAGE),
#endif
#if !USE_THREADSAFE_STATICS
		"-fno-threadsafe-statics",
#endif
		// "-O1",				
		// "-Xclang",
		// "-detailed-preprocessing-record",
		// "-fno-delayed-template-parsing",
		// "-fno-inline",
		"-gcodeview",
		"-g2"
#if USE_RESOURCE_DIR
		,"-resource-dir"
#endif
	};
#if USE_RESOURCE_DIR
	constexpr bool IsFString = std::is_same_v<typename TDecay<T>::Type::ElementType, FString>;
	constexpr bool IsCharStar = std::is_same_v<typename TDecay<T>::Type::ElementType, const char*>;
	
	static FString ResourceDir = GetPluginDir()/TEXT("Source/ThirdParty/ClingLibrary/LLVM/lib/clang/22");
	static FAnsiString ResourceDirAnsi = StringCast<ANSICHAR>(*ResourceDir).Get();
#endif
	if constexpr (TIsTArray<typename TDecay<T>::Type>::Value)
	{
		for (const char* Arg : CommonArgs)
		{
			if constexpr (IsFString)
				InOutCompileArgs.Add(Arg);
			else if constexpr (IsCharStar)
				InOutCompileArgs.Add(Arg);
		}
#if USE_RESOURCE_DIR
		if constexpr (IsFString)
			InOutCompileArgs.Add(ResourceDir);
		else if constexpr (IsCharStar)
			InOutCompileArgs.Add(*ResourceDirAnsi);
#endif
	}	
	static_assert(TIsTArray<typename TDecay<T>::Type>::Value, "T must be TArray<FString> or TArray<const char*>");
}

void UClingSetting::AppendCompileArgs(TArray<FString>& InOutCompileArgs)
{
	::AppendCompileArgs(InOutCompileArgs);
}

void UClingSetting::AppendCompileArgs(TArray<const char*>& InOutCompileArgs)
{
	::AppendCompileArgs(InOutCompileArgs);
}

const char* RuntimeArgs[] = {"-v",
"-Winvalid-offsetof" ,
"-Winconsistent-missing-override", 
"-Wdeprecated-enum-enum-conversion", 
"-Wswitch",
"-Wtautological-undefined-compare", 
"-Wgnu-string-literal-operator-template", 
"-Wunused-value"};

#define CLING_ADD_RUNTIME_ARGS \
if(bVerbose)\
	InOutRuntimeArgs.Add(RuntimeArgs[0]);\
if(bEnableInvalidOffsetOf)\
	InOutRuntimeArgs.Add(RuntimeArgs[1]);\
if(bEnableMissingOverride)\
	InOutRuntimeArgs.Add(RuntimeArgs[2]);\
if(bEnableDeprecatedEnumEnumConversion)\
	InOutRuntimeArgs.Add(RuntimeArgs[3]);\
if(bEnableInCompleteSwitch)\
	InOutRuntimeArgs.Add(RuntimeArgs[4]);\
if(bEnableAutoLogicalUndefinedCompare)\
	InOutRuntimeArgs.Add(RuntimeArgs[5]);\
if(bEnableStringLiteralOperatorTemplate)\
	InOutRuntimeArgs.Add(RuntimeArgs[6]);\
if(bEnableUnusedValue)\
	InOutRuntimeArgs.Add(RuntimeArgs[7]);\

void UClingSetting::AppendRuntimeArgs(FName ProfileName, TArray<FString>& InOutRuntimeArgs)
{
	CLING_ADD_RUNTIME_ARGS;
	const FClingPCHProfile& Profile = GetProfile(ProfileName);
	InOutRuntimeArgs.Append(Profile.RuntimeArgs);
}

void UClingSetting::AppendRuntimeArgs(FName ProfileName, TArray<const char*>& InOutRuntimeArgs)
{
	CLING_ADD_RUNTIME_ARGS;
	FClingPCHProfile& Profile = const_cast<FClingPCHProfile&>(GetProfile(ProfileName));
	const TArray<FString>& TargetArgs = Profile.RuntimeArgs;
	Profile.RuntimeArgsForConvert.SetNum(TargetArgs.Num());
	for (int32 i = 0; i < TargetArgs.Num(); i++)
	{
		Profile.RuntimeArgsForConvert[i] = StringCast<ANSICHAR>(*TargetArgs[i]).Get();
		InOutRuntimeArgs.Add(*Profile.RuntimeArgsForConvert[i]);
	}
}
#undef CLING_ADD_RUNTIME_ARGS

template<typename T>
void GetFileContent(const FString& FileName, T& Result)
{
	FString ModuleBuildInfoJson = IPluginManager::Get().FindPlugin("UECling")->GetBaseDir()/FileName;
	if constexpr (TIsTArray<typename TDecay<T>::Type>::Value)
	{
		FFileHelper::LoadFileToStringArray(Result,*ModuleBuildInfoJson);
	}
	else
	{
		FFileHelper::LoadFileToString(Result,*ModuleBuildInfoJson);	
	}
}

void UClingSetting::RefreshModuleIncludePaths()
{
	CachedMovedRoot.Reset();
	// auto& Module = FModuleManager::Get().GetModuleChecked<FClingRuntimeModule>(TEXT("ClingRuntime"));
	FString JsonString;
	::GetFileContent(TEXT("ModuleBuildInfos.json"),JsonString);
	// Parse the JSON string
	TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(JsonString);
	TSharedPtr<FJsonObject> JsonObject;    

	if (FJsonSerializer::Deserialize(JsonReader, JsonObject) && JsonObject.IsValid())
	{
		// Access the "Modules" object
		const TSharedPtr<FJsonObject>* ModulesObject;
		if (JsonObject->TryGetObjectField(TEXT("Modules"), ModulesObject) && ModulesObject->IsValid())
		{
			TMap<FName, FModuleCompileInfo> FreshModuleBuildInfos;
			for (const auto& Value : (*ModulesObject)->Values)
			{
				const TSharedPtr<FJsonObject> Module = Value.Value->AsObject();
				if (!Module.IsValid() || !FJsonObjectConverter::JsonObjectToUStruct(Module.ToSharedRef(), &FreshModuleBuildInfos.Add(FName(Value.Key))))
				{
					UE_LOG(LogCling, Error, TEXT("Invalid compile settings for module %s"), *Value.Key);
					return;
				}
			}
			ModuleBuildInfos = MoveTemp(FreshModuleBuildInfos);
		}
		else
		{
			UE_LOG(LogTemp, Error, TEXT("Failed to find 'Modules' object in JSON!"));
		}
	}
	else
	{
		UE_LOG(LogTemp, Error, TEXT("Failed to deserialize JSON!"));
	}
}

void UClingSetting::RefreshGeneratedHeaderIncludePaths()
{
	CachedMovedRoot.Reset();
	GeneratedHeaderIncludePaths.Reset(); 
	::GetFileContent(TEXT("GeneratedHeaderPaths.txt"),GeneratedHeaderIncludePaths);
}


// Common PCH content generation (shared across all profiles)
void GenerateCommonPCHContent(TArray<FString>& OutPCHLines, const TMap<FName, FModuleCompileInfo>& ModuleBuildInfos,
	bool bForNativeArtifact)
{
	OutPCHLines.Add(TEXT("#pragma once"));
	OutPCHLines.Add(TEXT("#include \"") + UClingSetting::GetGlobalBuildDefinsPath().Replace(TEXT("\\"), TEXT("/")) + TEXT("\""));

	for (const auto& ModuleBuildInfo : ModuleBuildInfos)
	{
		// Begin Definitions
		for (FString Define : ModuleBuildInfo.Value.PublicDefinitions)
		{
			Define.ReplaceCharInline('=',' ');
			OutPCHLines.Add(TEXT("#define ") + Define);
		}
		const FString MacroPrefix = TEXT("#define ") + ModuleBuildInfo.Value.Name.ToString().ToUpper();
		const TCHAR* Import = bForNativeArtifact && ModuleBuildInfo.Value.Type == TEXT("CPlusPlus")
			? TEXT(" __declspec(dllimport)") : TEXT("");
		OutPCHLines.Add(MacroPrefix + TEXT("_API") + Import);
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 9
		OutPCHLines.Add(MacroPrefix + TEXT("_NON_ATTRIBUTED_API") + Import);
#endif
	}

#if PLATFORM_WINDOWS && !defined(__clang__)
	// MSVC-built Core resolves these Windows declarations via the Win32
	// import libraries. Use its linkage in the Clang-generated native DLL.
	if (bForNativeArtifact)
	{
		OutPCHLines.Append({TEXT("#include \"CoreTypes.h\""), TEXT("#pragma push_macro(\"__clang__\")"),
			TEXT("#undef __clang__"), TEXT("#include \"Microsoft/MinimalWindowsApi.h\""),
			TEXT("#pragma pop_macro(\"__clang__\")")});
	}
	else
	{
		OutPCHLines.Add(TEXT("#include \"Microsoft/MinimalWindowsApi.h\""));
		OutPCHLines.Add(TEXT("#include \"Runtime/Core/Private/Microsoft/MinimalWindowsApi.cpp\""));
	}
#endif

	// default pch includes
	OutPCHLines.Add(TEXT("#include \"CoreMinimal.h\""));
	OutPCHLines.Add(TEXT("#include \"UObject/Object.h\""));
	OutPCHLines.Add(TEXT("#include \"Logging/LogMacros.h\""));
}

// Common RSP content generation (shared include paths)
void GenerateCommonRspContent(TArray<FString>& OutRspLines, const UClingSetting* Settings)
{
	OutRspLines.Add(TEXT("clang"));
	OutRspLines.Add(TEXT("-x c++-header"));

	// Add include paths
	auto AddInclude = [&OutRspLines](const FString& Include)
	{
		OutRspLines.Add(TEXT("-I \"") + Include.Replace(TEXT("\\"),TEXT("/")) + TEXT("\""));
	};
	const_cast<UClingSetting*>(Settings)->IterThroughIncludePaths(AddInclude);

	// Add compile arguments
	TArray<FString> CompileArgs;
	const_cast<UClingSetting*>(Settings)->AppendCompileArgs(CompileArgs);
	for (const FString& Arg : CompileArgs)
	{
		OutRspLines.Add(Arg.Contains(TEXT(" ")) ? TEXT("\"") + Arg.Replace(TEXT("\\"), TEXT("/")) + TEXT("\"") : Arg);
	}

	// align with clang-repl
	OutRspLines.Add(TEXT("-Xclang"));
	OutRspLines.Add(TEXT("-fincremental-extensions"));
}

void UClingSetting::GenerateRspFile()
{
	GenerateRspFileForProfile(TEXT("Default"));
}

static bool WriteProfileResponseFile(UClingSetting& Settings, const FClingPCHProfile& Profile,
	bool bForNativeArtifact = false, const FString& ResponseOverride = FString(), const FString& OutputOverride = FString())
{
	TArray<FString> RspLines;
	GenerateCommonRspContent(RspLines, &Settings);
	if (bForNativeArtifact)
	{
		RspLines.Add(TEXT("-fno-delayed-template-parsing"));
		// Also pass this to the reader. UBT can rewrite a byte-identical
		// definitions header while changing its mtime.
		RspLines.Add(TEXT("-fpch-validate-input-files-content"));
	}
	if (Profile.bInstantiateTemplates)
	{
		RspLines.Add(TEXT("-fpch-instantiate-templates"));
	}

	const FString PCHPath = Profile.GetPCHHeaderPath(bForNativeArtifact).Replace(TEXT("\\"), TEXT("/"));
	const FString RspPath = ResponseOverride.IsEmpty() ? Profile.GetRspFilePath(bForNativeArtifact) : ResponseOverride;
	const FString OutputPath = OutputOverride.IsEmpty() ? PCHPath + TEXT(".pch") : OutputOverride.Replace(TEXT("\\"), TEXT("/"));

	RspLines.Add(TEXT("-o \"") + OutputPath + TEXT("\""));
	RspLines.Add(TEXT("\"") + PCHPath + TEXT("\""));

	TArray<FString> Existing;
	if (FFileHelper::LoadFileToStringArray(Existing, *RspPath) && Existing.Num() == RspLines.Num())
	{
		bool bEqual = true;
		for (int32 Index = 0; Index < Existing.Num(); ++Index)
		{
			if (!Existing[Index].Equals(RspLines[Index], ESearchCase::CaseSensitive))
			{
				bEqual = false;
				break;
			}
		}
		if (bEqual) return true;
	}
	if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(RspPath), true) ||
		!FFileHelper::SaveStringArrayToFile(RspLines, *RspPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		UE_LOG(LogCling, Error, TEXT("Could not write PCH response file: %s"), *RspPath);
		return false;
	}
	return true;
}

void UClingSetting::GenerateRspFileForProfile(FName ProfileName)
{
	WriteProfileResponseFile(*this, GetProfile(ProfileName));
}

void UClingSetting::GeneratePCHHeaderFile(bool bForce)
{
	GeneratePCHHeaderFileForProfile(TEXT("Default"), bForce);
}

void UClingSetting::GeneratePCHHeaderFileForProfile(FName ProfileName, bool bForce)
{
	WritePCHHeader(ProfileName, bForce, false);
}

FString UClingSetting::GetEditorCommonHeader() const
{
	TArray<FString> Lines;
	GenerateCommonPCHContent(Lines, ModuleBuildInfos, true);
	return FString::Join(Lines, TEXT("\n")) + TEXT("\n");
}

void FClingPCHProfile::AppendIncludeDirectives(TArray<FString>& PCHLines, bool bIncludeSlate) const
{
	for (const FString& IncludeFile : AdditionalIncludeFiles)
	{
		PCHLines.Add(TEXT("#include \"") + IncludeFile + TEXT("\""));
	}
	if (bIncludeSlate && bPrecompileSlateHeaders)
	{
		// Prefix replay starts from a clean compiler. Keep stable Slate
		// declarations in its PCH for reuse across edits.
		PCHLines.Append({
			TEXT("#include \"Widgets/SBoxPanel.h\""),
			TEXT("#include \"Widgets/SOverlay.h\""),
			TEXT("#include \"Widgets/Layout/SBorder.h\""),
			TEXT("#include \"Widgets/Layout/SBox.h\""),
			TEXT("#include \"Widgets/Layout/SSpacer.h\""),
			TEXT("#include \"Widgets/Input/SButton.h\""),
			TEXT("#include \"Widgets/Text/STextBlock.h\"")
		});
	}
}

bool UClingSetting::WritePCHHeader(FName ProfileName, bool bForce, bool bForNativeArtifact)
{
	TArray<FString> PCHLines;
	GenerateCommonPCHContent(PCHLines, ModuleBuildInfos, bForNativeArtifact);
	const FClingPCHProfile& Profile = GetProfile(ProfileName);
	Profile.AppendIncludeDirectives(PCHLines, bForNativeArtifact && ModuleBuildInfos.Contains(TEXT("Slate")));

	const FString Content = FString::Join(PCHLines, TEXT("\n")) + TEXT("\n");
	const FString PCHPath = Profile.GetPCHHeaderPath(bForNativeArtifact);
	FString Existing;
	if (!bForce && FFileHelper::LoadFileToString(Existing, *PCHPath) && Existing.Equals(Content, ESearchCase::CaseSensitive))
	{
		return true;
	}

	if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(PCHPath), true) ||
		!FFileHelper::SaveStringToFile(Content, *PCHPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		UE_LOG(LogCling, Error, TEXT("Could not write PCH header: %s"), *PCHPath);
		return false;
	}
	return true;
}

void UClingSetting::UpdateBuildGlobalDefinesFile(bool bForce)
{
	const FString CopyDest = GetGlobalBuildDefinsPath();
	auto& FM = FFileManagerGeneric::Get();
	if (!bForce && FM.FileExists(*CopyDest))
	{
		return;
	}

	const FString EngineDir = FPaths::ConvertRelativePathToFull(FPaths::EngineDir());
	const FString FileSource = EngineDir / TEXT("Binaries/Win64/UECling/BuildGlobalDefines.h");
	if (!FM.FileExists(*FileSource))
	{
		UE_LOG(LogCling, Warning, TEXT("BuildGlobalDefines.h legacy source does not exist at: %s"), *FileSource);
		return;
	}
	FM.Copy(*CopyDest,*FileSource,true,true);
	UE_LOG(LogCling, Log, TEXT("BuildGlobalDefines.h copy to destination: %s"), *CopyDest);
}

void UClingSetting::GeneratePCH(bool bForce)
{
	GeneratePCHForProfile(TEXT("Default"), bForce);
}

void UClingSetting::GeneratePCHForProfile(FName ProfileName, bool bForce)
{
	TryGeneratePCHForProfile(ProfileName, bForce);
}

// Bound the check to the three generated files. Clang still validates the
// transitive headers, including content checks for changed timestamps.
static FString NativePCHInputs(const FString& Header, const FString& Response, const FString& Definitions)
{
	FBlake3 Hash;
	for (const FString* Path : {&Header, &Response, &Definitions})
	{
		TArray<uint8> Bytes;
		if (!FFileHelper::LoadFileToArray(Bytes, **Path)) return {};
		const int32 Size = Bytes.Num();
		Hash.Update(&Size, sizeof(Size));
		if (Size) Hash.Update(Bytes.GetData(), Size);
	}
	const auto Worker = IFileManager::Get().GetStatData(*FindClingCompilerWorker());
	if (!Worker.bIsValid || Worker.bIsDirectory) return {};
	return LexToString(Hash.Finalize()) + TEXT("-") + LexToString(Worker.FileSize) +
		TEXT("-") + LexToString(Worker.ModificationTime.GetTicks());
}

static FString NativePCHReceipt(const FString& Inputs, const FString& Binary)
{
	const auto File = IFileManager::Get().GetStatData(*Binary);
	if (Inputs.IsEmpty() || !File.bIsValid || File.bIsDirectory || File.FileSize <= 0) return {};
	return Inputs + TEXT("-") + LexToString(File.FileSize) + TEXT("-") + LexToString(File.ModificationTime.GetTicks());
}

bool UClingSetting::TryGeneratePCHForProfile(FName ProfileName, bool bForce, bool bForNativeArtifact, FString* OutAction, FClingCompileTrace* Trace)
{
	SCOPED_NAMED_EVENT(GeneratePCH, FColor::Red)
	const double StartSeconds = FPlatformTime::Seconds();
	const FClingPCHProfile& Profile = GetProfile(ProfileName);
	UpdateBuildGlobalDefinesFile(false);
	if (!WritePCHHeader(ProfileName, false, bForNativeArtifact) ||
		!WriteProfileResponseFile(*this, Profile, bForNativeArtifact))
	{
		return false;
	}

	auto& FM = FFileManagerGeneric::Get();
	FString PCHSourcePath = Profile.GetPCHHeaderPath(bForNativeArtifact);
	FString PCHBinaryPath = Profile.GetPCHBinaryPath(bForNativeArtifact);
	FString RspPath = Profile.GetRspFilePath(bForNativeArtifact);

	auto PCHSourceFileTime = FM.GetTimeStamp(*PCHSourcePath);
	auto BuildGlobalDefinesTime = FM.GetTimeStamp(*GetGlobalBuildDefinsPath());
	auto ResponseFileTime = FM.GetTimeStamp(*RspPath);
	auto PCHTime = FM.GetTimeStamp(*PCHBinaryPath);

	if (!FM.FileExists(*PCHSourcePath) || !FM.FileExists(*RspPath) || !FM.FileExists(*GetGlobalBuildDefinsPath()))
	{
		UE_LOG(LogCling, Error, TEXT("PCH [%s] is missing generated compile settings"), *ProfileName.ToString());
		return false;
	}
	const FString ReceiptPath = PCHBinaryPath + TEXT(".inputs");
	const FString Inputs = bForNativeArtifact ? NativePCHInputs(PCHSourcePath, RspPath, GetGlobalBuildDefinsPath()) : FString();
	FString Saved;
	const bool bCurrent = bForNativeArtifact
		? (!Inputs.IsEmpty() && FFileHelper::LoadFileToString(Saved, *ReceiptPath) && !Saved.IsEmpty() &&
			Saved.Equals(NativePCHReceipt(Inputs, PCHBinaryPath), ESearchCase::CaseSensitive))
		: (FM.FileExists(*PCHBinaryPath) && BuildGlobalDefinesTime <= PCHTime && PCHSourceFileTime <= PCHTime && ResponseFileTime <= PCHTime);
	if (!bForce && bCurrent)
	{
		if (Trace) Trace->Step(TEXT("Reuse PCH from disk"));
		if (OutAction) *OutAction = TEXT("Reused an up-to-date PCH from disk.");
		UE_LOG(LogCling, Log, TEXT("PCH [%s] generation skipped in %.3f ms (%s): %s"),
			*ProfileName.ToString(), (FPlatformTime::Seconds() - StartSeconds) * 1000.0,
			bForNativeArtifact ? TEXT("generated inputs match") : TEXT("timestamps up to date"), *PCHBinaryPath);
		return true;
	}

	const TCHAR* Reason = bForce ? TEXT("forced by request") :
		!FM.FileExists(*PCHBinaryPath) ? TEXT("no PCH on disk") :
		!bForNativeArtifact ? TEXT("outdated inputs") :
		Saved.IsEmpty() ? TEXT("no input record") :
		!Inputs.IsEmpty() && Saved.StartsWith(Inputs + TEXT("-"), ESearchCase::CaseSensitive)
			? TEXT("PCH size or timestamp changed") : TEXT("generated inputs or compiler changed");
	UE_LOG(LogCling, Display, TEXT("PCH [%s] generating: %s"), *ProfileName.ToString(), Reason);
	TUniquePtr<FClingCompileTrace> Standalone;
	if (!Trace)
	{
		Standalone = MakeUnique<FClingCompileTrace>(TEXT("PCH"), ProfileName.ToString(), TEXT("Build PCH"));
		Trace = Standalone.Get();
	}
	Trace->Step(TEXT("Build PCH"));
	const double CompilerStartSeconds = FPlatformTime::Seconds();
	int32 CompilerExitCode = -1;
#if PLATFORM_WINDOWS
	const FString Worker = FindClingCompilerWorker();
	const FString Generation = TEXT(".") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString StagingPCH = PCHBinaryPath + Generation + TEXT(".pch");
	const FString StagingRsp = RspPath + Generation + TEXT(".rsp");
	ON_SCOPE_EXIT
	{
		IFileManager::Get().Delete(*StagingPCH, false, true, true);
		IFileManager::Get().Delete(*StagingRsp, false, true, true);
	};
	FString Diagnostics;
	if (!FPaths::FileExists(Worker) || !WriteProfileResponseFile(*this, Profile, bForNativeArtifact, StagingRsp, StagingPCH))
	{
		UE_LOG(LogCling, Error, TEXT("Cannot prepare the isolated PCH build [%s] at %s"), *ProfileName.ToString(), *Worker);
		return false;
	}
	const FString Args = FString::Printf(TEXT("--compile-only \"%s\""), *StagingRsp);
	const bool bRan = FPlatformProcess::ExecProcess(*Worker, *Args, &CompilerExitCode, nullptr, &Diagnostics, nullptr, true);
	if (bForNativeArtifact && (Inputs.IsEmpty() || Inputs != NativePCHInputs(PCHSourcePath, RspPath, GetGlobalBuildDefinsPath())))
	{
		UE_LOG(LogCling, Error, TEXT("PCH [%s] inputs changed or became unavailable during compilation."), *ProfileName.ToString());
		return false;
	}
	if (!bRan || CompilerExitCode != 0 || IFileManager::Get().FileSize(*StagingPCH) <= 0 ||
		!::MoveFileExW(*StagingPCH, *PCHBinaryPath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		UE_LOG(LogCling, Error, TEXT("PCH [%s] isolated build or publication failed (exit=%d): %s"),
			*ProfileName.ToString(), CompilerExitCode, *Diagnostics);
		return false;
	}
	if (bForNativeArtifact && !FFileHelper::SaveStringToFile(NativePCHReceipt(Inputs, PCHBinaryPath),
		*ReceiptPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		UE_LOG(LogCling, Warning, TEXT("PCH [%s] built but could not save its input record."), *ProfileName.ToString());
	}
#else
	CompilerExitCode = CppImpl::CppInterpWrapper::CreatePCH(StringCast<ANSICHAR>(*(TEXT("@") + RspPath)).Get());
#endif
	const double EndSeconds = FPlatformTime::Seconds();
	const double CompilerMs = (EndSeconds - CompilerStartSeconds) * 1000.0;
	const double TotalMs = (EndSeconds - StartSeconds) * 1000.0;
	if (CompilerExitCode != 0 || !FM.FileExists(*PCHBinaryPath))
	{
		UE_LOG(LogCling, Error, TEXT("PCH [%s] generation failed (exit=%d, compiler=%.3f ms, total=%.3f ms): %s"),
			*ProfileName.ToString(), CompilerExitCode, CompilerMs, TotalMs, *PCHBinaryPath);
		return false;
	}
	if (Standalone) Standalone->Finish();
	if (OutAction) *OutAction = FString::Printf(TEXT("Generated PCH in %.2f s (%s)."), TotalMs / 1000.0, Reason);
	UE_LOG(LogCling, Log, TEXT("PCH [%s] generated (exit=%d, compiler=%.3f ms, total=%.3f ms): %s"),
		*ProfileName.ToString(), CompilerExitCode, CompilerMs, TotalMs, *PCHBinaryPath);
	return true;
}

void UClingSetting::GenerateAllPCHProfiles(bool bForce)
{
	SCOPED_NAMED_EVENT(GenerateAllPCHProfiles, FColor::Orange)
	// Generate default profile
	if (DefaultPCHProfile.bEnabled)
	{
		UE_LOG(LogCling, Log, TEXT("Generating default PCH profile"));
		GeneratePCHForProfile(TEXT("Default"), bForce);
	}

	// Generate additional profiles
	for (const FClingPCHProfile& Profile : PCHProfiles)
	{
		if (Profile.bEnabled)
		{
			UE_LOG(LogCling, Log, TEXT("Generating PCH profile: %s"), *Profile.ProfileName.ToString());
			GeneratePCHForProfile(Profile.ProfileName, bForce);
		}
		else
		{
			UE_LOG(LogCling, Log, TEXT("Skipping disabled PCH profile: %s"), *Profile.ProfileName.ToString());
		}
	}
}

void UClingSetting::IterThroughIncludePaths(TFunction<void(const FString&)> InFunc)
{	
	InFunc(FPaths::ConvertRelativePathToFull(FPaths::EngineSourceDir()));
	if (!CachedMovedRoot.IsSet()) CachedMovedRoot = MovedEngineRoot(*this);
	const FString& MovedRoot = CachedMovedRoot.GetValue();
	const auto AddCompilePath = [&InFunc, &MovedRoot](const FString& Path)
	{
		FString Resolved;
		if (ResolveCompilePath(Path, MovedRoot, Resolved))
		{
			InFunc(Resolved);
		}
	};
	for (auto& ModuleBuildInfo : ModuleBuildInfos)
	{
		// Begin IncludePaths
		for (const auto& PublicIncludePath : ModuleBuildInfo.Value.PublicIncludePaths)
		{
			AddCompilePath(PublicIncludePath);
		}
		// We don't need to add Private Include Path! A module should not add the path to headers
		// that can be included by other modules in PrivateIncludePaths
		// for (const auto& PrivateIncludePath : ModuleBuildInfo.Value.PrivateIncludePaths)
		// {
		// 	AddInclude(PrivateIncludePath);
		// }
		// Begin Public lSystem Include Paths
		for (const auto& PublicSystemIncludePath : ModuleBuildInfo.Value.PublicSystemIncludePaths)
		{
			AddCompilePath(PublicSystemIncludePath);
		}
		if (!ModuleBuildInfo.Value.Directory.Contains(TEXT("Engine/Source")) &&
			!ModuleBuildInfo.Value.Directory.StartsWith(TEXT("$(EngineDir)/Source/")))
		{
			AddCompilePath(ModuleBuildInfo.Value.Directory);
		}
	}
	for (const auto& GeneratedHeaderIncludePath : GeneratedHeaderIncludePaths)
	{
		AddCompilePath(GeneratedHeaderIncludePath);
	}
}
