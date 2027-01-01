#pragma once

#include "CoreMinimal.h"
#include "Engine/Blueprint.h"
#include "ClingMethodSignature.h"
#include "ClingScriptBlueprintGeneratedClass.h"
#include "ClingScriptBlueprint.generated.h"

#if WITH_EDITOR
// A candidate is prepared by the external compiler before changing the asset.
// Keep the previous generation callable while the user is typing or fixing errors.
struct FClingMethodProgram
{
	struct FMethod : FClingMethodSignature
	{
		FMethod(const FClingMethodSignature& Signature, FString InBody, int32 InLine)
			: FClingMethodSignature(Signature), Body(MoveTemp(InBody)), Line(InLine) {}
		FString Body;
		int32 Line = 1;
		int32 DeclarationLine = 1;
	};
	FString Includes;
	FClingCppClass Cpp;
	FString DeclaredName;
	const UClass* BaseClass = nullptr;
	TArray<TPair<FString, FString>> Fields;
	TArray<FMethod> Methods;
	FClingMethodInterface Parent;
	TMap<FString, FClingMethodInterface> Interfaces;
	// Only set by RestoreAccepted. Ordinary edits always build a new candidate.
	bool bRestoreAccepted = false;
};

// C ABI used only for the duration of a synchronous method call.
struct FClingMethodCall
{
	void* Context;
	void (*Dispatch)(void*, UObject*, const TCHAR*, uint32, void**, void*);
};

// Only for editor automation. Counts dispatches, not elapsed time.
struct FClingSlotCounters
{
	int32 Frames = 0, PublicEvents = 0, NativeCalls = 0;
	int32 Slots = 0, PeerSlots = 0, Super = 0, Plans = 0, ParentChecks = 0;
};

struct FClingDispatchPlan;
struct FClingMethodBinding
{
	FClingMethodBinding() = default;
	FClingMethodBinding(FClingMethodBinding&&) = default;
	FClingMethodBinding& operator=(FClingMethodBinding&&) = default;
	FClingMethodBinding(const FClingMethodBinding&) = delete;
	FClingMethodBinding& operator=(const FClingMethodBinding&) = delete;

	bool bReady = false;
	TSharedPtr<const FClingScriptClassLayout> Layout;
	TMap<FString, TSharedPtr<const FClingScriptClassLayout>> ImportedLayouts;
	FString CompilerLabel;
	FString CompilerDetail;
	// Successful builds may still have warnings. Keep them with this publication,
	// separate from failure status and the serialized script document.
	FString CompilerMessages;
	FGuid Revision;

private:
	// The editor can move a candidate into the asset. Only the asset may
	// resolve a method to the implementation for a particular revision.
	friend class UClingScriptBlueprint;

	TSharedPtr<struct FClingScriptArtifact> Artifact;
	TSharedPtr<const struct FClingScriptVersion> Version;

	// Only pointers to live, initialized values cross the DLL boundary.
	using FInvoke = void (*)(UObject*, const FClingMethodCall*, void**, void*);
	struct FEntry
	{
		FClingMethodSignature Signature;
		FInvoke Invoke = nullptr;
		int32 DispatchSlot = INDEX_NONE;
	};
	friend struct FClingDispatchPlan;
	// Indices belong to this compiled generation only. A previous version can
	// be selected again by undo without ever patching a live code pointer.
	TArray<FEntry> Entries;
	TMap<FName, int32> ByName;
	const FEntry* FindEntry(FName Name) const
	{
		const int32* Index = ByName.Find(Name);
		return Index ? &Entries[*Index] : nullptr;
	}
	TArray<FName> DispatchNames;
	uint64 Generation = 0;
	mutable TArray<TSharedPtr<FClingDispatchPlan>> Plans;
	// Keep class-only imports alive through GC, including cycles and one-step undo.
	TMap<FString, TObjectPtr<class UClingScriptBlueprint>> ClassImports;

public:
	// Size and alignment from the actual C++ compiler for every transmitted type.
	TMap<FString, FIntPoint> Layouts;
	// The native peer path has no FProperty. Compare the compiler's resolved
	// type identity as well as size and alignment on the two sides.
	TMap<FString, FString> NativeTypes;
	FClingMethodInterface Parent;
	TMap<FString, FClingMethodInterface> Interfaces;
	TArray<TPair<FName, FString>> Fields;
};
#endif

// One serialized binding per script, independent of object layout and code.
// Only native type metadata is held strongly. The selected asset stays soft.
USTRUCT()
struct FClingScriptAssetReference
{
	GENERATED_BODY()

	UPROPERTY()
	FSoftObjectPath Target;

	UPROPERTY()
	TObjectPtr<UClass> Type = nullptr;

	UPROPERTY()
	bool bGeneratedClass = false;
};

UCLASS(BlueprintType)
class CLINGRUNTIME_API UClingScriptBlueprint : public UBlueprint
{
	GENERATED_BODY()

public:
	UPROPERTY()
	FString SourceCode;

	/** Existing assets retain their original full-source save path. */
	UPROPERTY()
	bool bNativeMethod = false;

#if WITH_EDITORONLY_DATA
	/** A configuration child edits its parent's real files. No second copy of the C++ document. */
	UPROPERTY()
	FString NativeScriptHeader;

	/** Stable names used by ScriptAsset<T> and ScriptClass<T>. Paths never enter Worker source. */
	UPROPERTY()
	TMap<FName, FClingScriptAssetReference> ScriptAssets;

	/** Exact user text including comments. Empty for the original Evaluate-only assets. */
	UPROPERTY()
	FString MethodDocument;

	/** Accepted inline UCLASS options which have no corresponding UBlueprint field.
	 * Kismet also runs on load and undo, when the source editor need not exist. */
	UPROPERTY()
	bool bScriptBlueprintable = false;

	/** None inherits the parent setting. Only Actor scripts may override it. */
	UPROPERTY()
	FName ScriptPlacement;

	/** Compact declarations for unloaded editor assets. Never includes method bodies or drafts. */
	UPROPERTY()
	FString PublishedScriptAPI;

	/** Participates in UE undo/redo. A revision never contains a native address. */
	UPROPERTY()
	FGuid MethodRevision;

	/** Saving unfinished work must not overwrite the last accepted declaration or its graphs. */
	UPROPERTY()
	FString MethodDraft;

	UPROPERTY()
	bool bHasMethodDraft = false;
#endif

#if WITH_EDITOR
	static void AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector);
	virtual void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const override;
	/** Keep a native C++ name available even when the asset has the same short name. */
	bool ConflictsWithNativeClassName() const;
	// A Worker result must not replace code or property storage still borrowed by an active native call.
	static bool CanCompileMethods(FString& Error);
#if WITH_DEV_AUTOMATION_TESTS
	static void SetSlotCounters(FClingSlotCounters* Counters);
#endif
	bool GenerateMethodSource(const FClingMethodProgram& Program, FClingMethodSource& Output, FString& Error) const;
	bool PrepareMethods(const FClingMethodProgram& Program, FClingMethodBinding& Candidate, FString& Error,
		class FClingCompileTrace* Trace = nullptr, class FClingMethodBuild* Prepared = nullptr) const;
	// The compiler reads this only after the previous class has been reinstanced.
	TSharedPtr<const FClingScriptClassLayout> PendingLayout;
	TSharedPtr<const FClingScriptClassLayout> CompilationLayout() const;
	bool PublishMethods(FClingMethodBinding&& Candidate, FString& Error);
	bool InvokeMethod(UObject* Instance, int32 Value, int32& Result) const;
	bool InvokeNamedMethod(UObject* Instance, FName Name, int32 Value, int32& Result) const;
	bool HasCompiledMethod() const { return ActiveBinding() != nullptr; }
	FString GetCompilerLabel() const { const auto* B = ActiveBinding(); return B ? B->CompilerLabel : FString(); }
	FString GetCompilerDetail() const { const auto* B = ActiveBinding(); return B ? B->CompilerDetail : FString(); }
	FString GetCompilerMessages() const { const auto* B = ActiveBinding(); return B ? B->CompilerMessages : FString(); }

	virtual UClass* GetBlueprintClass() const override;

	virtual bool SupportedByDefaultBlueprintFactory() const override
	{
		return false;
	}

	static bool ValidateGeneratedClass(const UClass* InClass);

private:
	friend class UClingBlueprintFunctionLibrary;
	friend struct FClingDispatchPlan;
	struct FResolvedMethod
	{
		const UClingScriptBlueprint* Owner;
		// A nested call can publish another version before the next use.
		uint64 Generation;
		int32 EntryIndex;
	};
	bool ResolveInterface(UObject* Instance, const FClingMethodInterface& Expected, const FClingMethodBinding& Caller,
		TArray<FResolvedMethod>& Functions, FString& Error) const;
	bool InvokeNative(UObject* Instance, const FClingMethodBinding& Active, const FClingMethodBinding::FEntry& Entry,
		void** Inputs, void* Result, FString& Error) const;
	bool InvokeMethodFrame(UObject* Instance, UFunction* Function, TConstArrayView<FProperty*> Properties,
		TArrayView<void*> Values, FString& Error) const;

	// Session-only. Never persist a code address or property offsets in an asset.
	const FClingMethodBinding* ActiveBinding() const;
	FClingMethodBinding Binding;
	FClingMethodBinding PreviousBinding;
#endif
};
