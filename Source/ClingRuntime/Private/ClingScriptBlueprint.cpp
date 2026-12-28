#include "ClingScriptBlueprint.h"
#include "ClingScriptBlueprintGeneratedClass.h"

#if WITH_EDITOR
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/UObjectGlobals.h"

bool UClingScriptBlueprint::ConflictsWithNativeClassName() const
{
	// Look up the short name only among loaded classes. Never load a package
	// just to decide whether the optional alias (e.g. UObject) can be emitted.
	if (!ParentClass) return false;
	TArray<UObject*> Candidates;
	StaticFindAllObjectsFastSafe(Candidates, UClass::StaticClass(), GetFName());
	for (UObject* Candidate : Candidates)
	{
		const UClass* Type = Cast<UClass>(Candidate);
		if (IsValid(Type) && Type->HasAnyClassFlags(CLASS_Native) &&
			FCString::Strcmp(Type->GetPrefixCPP(), ParentClass->GetPrefixCPP()) == 0 &&
			Type->GetName().Equals(GetName(), ESearchCase::CaseSensitive)) return true;
	}
	return false;
}

void UClingScriptBlueprint::AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector)
{
	auto* Script = CastChecked<UClingScriptBlueprint>(InThis);
	for (auto* Active : {&Script->Binding, &Script->PreviousBinding})
	{
		for (auto& Import : Active->ClassImports) Collector.AddReferencedObject(Import.Value, Script);
	}
	Super::AddReferencedObjects(InThis, Collector);
}

void UClingScriptBlueprint::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
	Super::GetAssetRegistryTags(Context);
	Context.AddTag(FAssetRegistryTag(TEXT("ClingInlineParent"),
		bNativeMethod && NativeScriptHeader.IsEmpty() && !MethodDocument.IsEmpty() ? TEXT("True") : TEXT("False"),
		FAssetRegistryTag::TT_Hidden));
	// A missing tag identifies older assets. An empty interface is a known,
	// unpublished asset or a configuration child with its own native header.
	Context.AddTag(FAssetRegistryTag(GET_MEMBER_NAME_CHECKED(UClingScriptBlueprint, PublishedScriptAPI),
		PublishedScriptAPI.IsEmpty() ? FString(TEXT("-")) : PublishedScriptAPI, FAssetRegistryTag::TT_Hidden));
}

// The inline HasCompiledMethod() query also ships in the editor used for Cook.
// Only the full authoring plugin populates the session bindings.
const FClingMethodBinding* UClingScriptBlueprint::ActiveBinding() const
{
	if (Binding.Revision == MethodRevision && Binding.bReady) return &Binding;
	if (PreviousBinding.Revision == MethodRevision && PreviousBinding.bReady) return &PreviousBinding;
	return nullptr;
}

UClass* UClingScriptBlueprint::GetBlueprintClass() const
{
	return UClingScriptBlueprintGeneratedClass::StaticClass();
}

bool UClingScriptBlueprint::ValidateGeneratedClass(const UClass* InClass)
{
	return Cast<UClingScriptBlueprintGeneratedClass>(InClass) != nullptr;
}
#endif
