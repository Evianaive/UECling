// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"
#include "ClingSetting.generated.h"

/**
 * PCH Configuration Profile
 * Defines a precompiled header configuration with its own header file and include list
 */
USTRUCT(BlueprintType)
struct FClingPCHProfile
{
	GENERATED_BODY()
	
	/** Profile name */
	UPROPERTY(EditAnywhere, Config, Category = "PCH")
	FName ProfileName;
	
	// Todo create a menu from module info to select file
	/** Additional include files to be added to this PCH */
	UPROPERTY(EditAnywhere, Config, Category = "PCH")
	TArray<FString> AdditionalIncludeFiles;

	/** Precompile common Slate headers for notebook DLL compilation when Slate is available. */
	UPROPERTY(EditAnywhere, Config, Category = "PCH")
	bool bPrecompileSlateHeaders = false;

	/** Perform pending template instantiations while building this profile's PCH. */
	UPROPERTY(EditAnywhere, Config, Category = "PCH")
	bool bInstantiateTemplates = false;

	/** Custom runtime arguments for interpreters using this PCH */
	UPROPERTY(EditAnywhere, Config, Category = "PCH")
	TArray<FString> RuntimeArgs;
	
	// temporary for holding char* for args
	TArray<FAnsiString> RuntimeArgsForConvert; 

	/** Whether this profile is enabled */
	UPROPERTY(EditAnywhere, Config, Category = "PCH")
	bool bEnabled = true;

	/** Target number of pre-warmed interpreters for this profile */
	UPROPERTY(EditAnywhere, Config, Category = "PCH", meta = (ClampMin = "0", ClampMax = "10"))
	int32 PoolSize = 1;

	/** Append the profile's headers without requiring a compiled PCH. */
	CLINGRUNTIME_API void AppendIncludeDirectives(TArray<FString>& Lines, bool bIncludeSlate) const;

	/** Get the PCH header file path for this profile */
	FString GetPCHHeaderPath(bool bForNativeArtifact = false) const;

	/** Get the PCH binary file path for this profile */
	FString GetPCHBinaryPath(bool bForNativeArtifact = false) const;

	/** Get the RSP file path for this profile */
	FString GetRspFilePath(bool bForNativeArtifact = false) const;
};

/**
 * 
 */
USTRUCT()
struct FRuntimeDependencies
{
	GENERATED_BODY()
	UPROPERTY(VisibleAnywhere)
	FString Path;
	UPROPERTY(VisibleAnywhere)
	FString Type;
};

USTRUCT(BlueprintType)
struct FModuleCompileInfo
{
	GENERATED_BODY()

	UPROPERTY(VisibleAnywhere)
	FName Name;
	UPROPERTY(VisibleAnywhere)
	FString Type;
	UPROPERTY(VisibleAnywhere)
	FString Directory;
	UPROPERTY(VisibleAnywhere)
	FString Rules;
	UPROPERTY(VisibleAnywhere)
	FName PCHUsage;
	UPROPERTY(VisibleAnywhere)
	bool ChainSharedPCH{0};
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PublicDependencyModules;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PublicIncludePathModules;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PrivateDependencyModules;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PrivateIncludePathModules;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> DynamicallyLoadedModules;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PublicSystemIncludePaths;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PublicIncludePaths;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> InternalIncludePaths;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PrivateIncludePaths;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PublicLibraries;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PublicSystemLibraries;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PublicSystemLibraryPaths;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PublicFrameworks;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PublicWeakFrameworks;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PublicDelayLoadDLLs;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> PublicDefinitions;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> CircularlyReferencedModules;
	UPROPERTY(VisibleAnywhere)
	TArray<FRuntimeDependencies> RuntimeDependencies;
};

/** Layout of the independent Win64 Editor PCM cache. Adopted file packages keep their original module map. */
UENUM()
enum class EClingEditorPcmGraph : uint8
{
	Standard UMETA(DisplayName = "Standard + On-Demand Modules"),
	Direct UMETA(DisplayName = "Direct Headers + On-Demand Modules"),
	Observed UMETA(DisplayName = "Observed Dependencies + On-Demand Modules")
};

UCLASS(Config=Cling, DefaultConfig)
class CLINGRUNTIME_API UClingSetting : public UDeveloperSettings
{
	GENERATED_BODY()
public:
	UClingSetting();
	virtual FName GetCategoryName() const override;
	virtual FName GetContainerName() const override;
	virtual FName GetSectionName() const override;

#if WITH_EDITOR
	virtual void PostEditChangeProperty(struct FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

	UPROPERTY(EditAnywhere,Config)
	FDirectoryPath PathForLambdaScriptCompile;
	UPROPERTY(EditAnywhere,Config)
	FDirectoryPath PathForFunctionLibrarySync;

	UPROPERTY(EditAnywhere,Config,DisplayName="Verbose (Enable verbose output)")
	bool bVerbose{false};
	/** Project-relative folder for file scripts, new C++ drafts and Script Struct mirrors. Move existing sources separately with the Editor closed. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Files", meta = (ConfigRestartRequired = true, DisplayName = "Script Source Directory"))
	FString ScriptSourceDirectory = TEXT("Scripts");
	/** Use module debug information for automatic Win64 script profiles. Turn off to emit more standalone type information in the PDB. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Files", meta = (ConfigRestartRequired = true, DisplayName = "Fast Script Debug Info"))
	bool bFastScriptDebugInfo = true;
	/** Let Clang defer file queries by storing header sizes in generated module maps. Changing this rebuilds the affected cached inputs. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Files", meta = (DisplayName = "Lazy Module Header Lookup"))
	bool bLazyModuleHeaderLookup = true;

	/** Reuse native reflection types only on a matching engine after comparing the generated files with stock UHT. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Files", meta = (ConfigRestartRequired = true, DisplayName = "Reuse Verified UHT Session"))
	bool bReuseScriptUhtSession = true;

	/** Reuse the last module scan for eligible property edits after the current compile confirms the dependencies. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Files", meta = (ConfigRestartRequired = true, DisplayName = "Reuse Verified Script Dependencies"))
	bool bReuseScriptDependencies = true;

	/** Share verified CodeView type records between file builds with Fast Script Debug Info. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Files", meta = (ConfigRestartRequired = true, EditCondition = "bFastScriptDebugInfo", DisplayName = "Reuse PCM Debug Types"))
	bool bReuseScriptPcmTypes = true;

	/** Experimental. Reuse verified code for three unoptimized UE math methods on the fast debug path. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Files", meta = (ConfigRestartRequired = true, EditCondition = "bFastScriptDebugInfo", DisplayName = "Reuse PCM Math Methods (Experimental)"))
	bool bReuseScriptPcmMethods = false;

	/** Emit stable entries for eligible Win64 script methods. Uses no-exception C++ and an additional call boundary. Requires the matching file Worker. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Files", meta = (ConfigRestartRequired = true, DisplayName = "Reload Script Functions (Experimental)"))
	bool bReloadScriptFunctions = false;

	/** Use stable entries only for verified out-of-line Script Struct methods. Requires the matching Win64 file Worker. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Files", meta = (ConfigRestartRequired = true, EditCondition = "!bReloadScriptFunctions", DisplayName = "Reload Script Struct Methods Only (Experimental)"))
	bool bReloadScriptStructMethods = false;

	/** Prepare at most one file parent in the background. Reuse declarations and earlier function bodies only when the source prefix and dependencies match. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Files", meta = (ConfigRestartRequired = true, DisplayName = "Prewarm Script Definitions (Experimental)"))
	bool bPrewarmScriptDefinitions = false;

	/** Shared by Script Blueprints and Notebook. Direct and Observed require a separate first build. An incompatible graph falls back to Standard. */
	UPROPERTY(EditAnywhere, Config, Category = "Editor Compiler", AdvancedDisplay, meta = (ConfigRestartRequired = true, DisplayName = "Editor PCM Layout"))
	EClingEditorPcmGraph EditorPcmGraph = EClingEditorPcmGraph::Standard;

	/** Use an idle linker to recheck large batches. 0 selects up to four jobs, 1 forces serial verification. Limited to half the physical cores. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Blueprints", meta = (ConfigRestartRequired = true, ClampMin = "0", ClampMax = "8", DisplayName = "Input Check Jobs"))
	int32 ScriptInputCheckJobs = 0;

	/** Preload up to two scripts and retain up to eight repeatedly edited scripts per profile when memory allows. A cold edit never waits for the prefetch. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Blueprints", meta = (ConfigRestartRequired = true, DisplayName = "Preload Imported Modules"))
	bool bPreloadScriptModules = true;

	/** Replay a verified include prefix and selected template instantiations. Unsupported scripts use normal parsing. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Blueprints", meta = (ConfigRestartRequired = true, EditCondition = "bPreloadScriptModules", DisplayName = "Prewarm Template Definitions"))
	bool bPrewarmScriptTemplates = true;

	/** Prepare supported container operations in the optional template PCM after its module dependencies are ready. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Blueprints", meta = (ConfigRestartRequired = true, DisplayName = "Prepare Container Operations"))
	bool bPrepareScriptContainers = true;

	/** Keep the accepted constructor for a method-only edit after checking its inputs and both layouts. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Blueprints", meta = (ConfigRestartRequired = true, DisplayName = "Reuse Verified Class Constructor"))
	bool bReuseScriptConstructor = true;

	/** Restore compatible, already loaded, independent siblings together before PIE. Never loads extra assets. */
	UPROPERTY(EditAnywhere, Config, Category = "Script Blueprints", meta = (ConfigRestartRequired = true, DisplayName = "Group Compatible Scripts Before Play"))
	bool bBatchScriptDLLs = true;

	UPROPERTY(EditAnywhere,Config,DisplayName="-Winvalid-offsetof (Enable warning when using offsetof macro on non-standard-layout (non-POD) types, which is undefined behavior per C++ standard)")
	bool bEnableInvalidOffsetOf{false};
	UPROPERTY(EditAnywhere,Config,DisplayName="-Winconsistent-missing-override (Enable warning when some overrides of a virtual function use override keyword while others omit it in the same inheritance hierarchy)")
	bool bEnableMissingOverride{false};
	UPROPERTY(EditAnywhere,Config,DisplayName="-Wdeprecated-enum-enum-conversion (Enable warning for deprecated arithmetic operations/comparisons between different enumeration types in C++20)")
	bool bEnableDeprecatedEnumEnumConversion{false};
	UPROPERTY(EditAnywhere,Config,DisplayName="-Wswitch (Enable warning for incomplete switch statements)")
	bool bEnableInCompleteSwitch{false};
	UPROPERTY(EditAnywhere,Config,DisplayName="-Wtautological-undefined-compare (Enable warning for comparisons that are always true/false due to undefined behavior)")
	bool bEnableAutoLogicalUndefinedCompare{false};
	UPROPERTY(EditAnywhere,Config,DisplayName="-Wgnu-string-literal-operator-template (Enable warning for GNU extension: string literal operator templates)")
	bool bEnableStringLiteralOperatorTemplate{false};
	UPROPERTY(EditAnywhere,Config,DisplayName="-Wunused-value (Enable warning when a value is not used)")
	bool bEnableUnusedValue{false};
	
	// Todo Can't be use in clang-repl based
	UPROPERTY(EditAnywhere,Config,DisplayName="Allow Redefine")
	bool bAllowRedefine{true};
	
	UPROPERTY(VisibleAnywhere)
	TMap<FName,FModuleCompileInfo> ModuleBuildInfos;
	UPROPERTY(VisibleAnywhere)
	TArray<FString> GeneratedHeaderIncludePaths;

	/** Default PCH profile (not in array) */
	UPROPERTY(EditAnywhere, Config, Category = "PCH")
	FClingPCHProfile DefaultPCHProfile;

	/** Additional PCH Profiles */
	UPROPERTY(EditAnywhere, Config, Category = "PCH")
	TArray<FClingPCHProfile> PCHProfiles;

	/** Find profile by name (searches both default and array), always returns valid profile */
	const FClingPCHProfile& GetProfile(FName ProfileName) const;

	static FString GetGlobalBuildDefinsPath();
	/** Native module definitions and common includes for source analysis only. */
	FString GetEditorCommonHeader() const;
	void RefreshIncludePaths();
	
	void AppendCompileArgs(TArray<FString>& InOutCompileArgs);
	void AppendCompileArgs(TArray<const char*>& InOutCompileArgs);
	
	void AppendRuntimeArgs(FName ProfileName, TArray<FString>& InOutRuntimeArgs);
	void AppendRuntimeArgs(FName ProfileName, TArray<const char*>& Argv);
	
	UFUNCTION(BlueprintCallable,CallInEditor)
	void RefreshModuleIncludePaths();
	UFUNCTION(BlueprintCallable,CallInEditor)
	void RefreshGeneratedHeaderIncludePaths();

	/** Generate RSP file for a specific PCH profile */
	UFUNCTION(BlueprintCallable,CallInEditor)
	void GenerateRspFile();
	UFUNCTION(BlueprintCallable,CallInEditor, meta=(DisplayName="Generate RSP File (Profile)"))
	void GenerateRspFileForProfile(FName ProfileName);

	/** Generate PCH header file for a specific profile */
	UFUNCTION(BlueprintCallable, CallInEditor)
	void GeneratePCHHeaderFile(bool bForce = false);
	UFUNCTION(BlueprintCallable,CallInEditor, meta=(DisplayName="Generate PCH Header File (Profile)"))
	void GeneratePCHHeaderFileForProfile(FName ProfileName, bool bForce = false);

	/** Updates the generated BuildGlobalDefines.h file from engine binaries to the plugin source directory
	 * if not exist or bForce = true*/
	UFUNCTION(BlueprintCallable, CallInEditor)
	void UpdateBuildGlobalDefinesFile(bool bForce = false);

	/** Generate PCH binary for a specific profile */
	UFUNCTION(BlueprintCallable, CallInEditor)
	void GeneratePCH(bool bForce = false);
	UFUNCTION(BlueprintCallable, CallInEditor, meta=(DisplayName="Generate PCH (Profile)"))
	void GeneratePCHForProfile(FName ProfileName, bool bForce = false);
	bool TryGeneratePCHForProfile(FName ProfileName, bool bForce = false, bool bForNativeArtifact = false,
		FString* OutAction = nullptr, class FClingCompileTrace* Trace = nullptr);

	/** Generate all enabled PCH profiles */
	UFUNCTION(BlueprintCallable)
	void GenerateAllPCHProfiles(bool bForce = false);
	UFUNCTION(CallInEditor)
	void ReGenerateAllPCHs(){GenerateAllPCHProfiles(true);}
	
	void IterThroughIncludePaths(TFunction<void(const FString&)> InFunc);
private:
	// Share the checked mapping between the PCH, its consumers and the editor
	// for this exact pair of exports. An empty string means no remap.
	TOptional<FString> CachedMovedRoot;
	bool WritePCHHeader(FName ProfileName, bool bForce, bool bForNativeArtifact);

};
