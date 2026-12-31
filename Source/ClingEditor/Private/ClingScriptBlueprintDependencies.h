#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "Delegates/IDelegateInstance.h"
#include "UObject/StrongObjectPtr.h"

class UBlueprint;
class UClass;

// Capture before FReload redirects class references. Keep the editor objects
// alive and observe which Blueprints the engine recompiles during replacement.
class FClingScriptBlueprintDependencies
{
public:
	explicit FClingScriptBlueprintDependencies(const TMap<UClass*, UClass*>& OldToNewClasses);
	explicit FClingScriptBlueprintDependencies(const UClass& RetiredClass);
	explicit FClingScriptBlueprintDependencies(const TSet<const UClass*>& Batch);
	~FClingScriptBlueprintDependencies();

	FClingScriptBlueprintDependencies(const FClingScriptBlueprintDependencies&) = delete;
	FClingScriptBlueprintDependencies& operator=(const FClingScriptBlueprintDependencies&) = delete;

	// Run after FReload leaves scope. Preserve in-memory edits and verify that
	// consumers compile against the replacement types before committing.
	bool Recompile();

	static TArray<FString> ListLoadedAssetPaths(const UClass& ScriptClass);
	static bool CheckPropertyUsers(UClass* ScriptClass, const TArray<FName>& Added, const TArray<FName>& RemovedOrRetyped, FString& Reason);

private:
	struct FEntry
	{
		TStrongObjectPtr<UBlueprint> Blueprint;
		FDelegateHandle CompiledHandle;
		int32 ClassDepth = 0;
		bool bInheritsReplacedClass = false;
		bool bPackageWasDirty = false;
	};

	void OnBlueprintCompiled(UBlueprint* Blueprint);
	void Capture(const TSet<const UClass*>& AffectedClasses);

	TArray<FEntry> Entries;
	TSet<const UClass*> RetiredClasses;
	TSet<UBlueprint*> CompiledSinceCapture;
};
