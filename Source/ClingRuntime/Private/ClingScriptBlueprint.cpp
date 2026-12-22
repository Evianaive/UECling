#include "ClingScriptBlueprint.h"
#include "ClingScriptBlueprintGeneratedClass.h"

#if WITH_EDITOR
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
