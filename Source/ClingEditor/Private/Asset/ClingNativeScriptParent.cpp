#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "ClingScriptBlueprint.h"
#include "Components/ActorComponent.h"
#include "GameFramework/Actor.h"
#include "Misc/Paths.h"

namespace
{
FString ParentInclude(const UClass& Base)
{
	if (&Base == UObject::StaticClass()) return TEXT("UObject/Object.h");
	if (&Base == AActor::StaticClass()) return TEXT("GameFramework/Actor.h");
	if (&Base == UActorComponent::StaticClass()) return TEXT("Components/ActorComponent.h");
	FString Path = Base.GetMetaData(TEXT("IncludePath"));
	if (Path.IsEmpty())
	{
		Path = Base.GetMetaData(TEXT("ModuleRelativePath"));
		if (!Path.RemoveFromStart(TEXT("Public/"))) Path.RemoveFromStart(TEXT("Classes/"));
	}
	FPaths::NormalizeFilename(Path);
	if (!Path.EndsWith(TEXT(".h")) || !FPaths::IsRelative(Path) || Path.StartsWith(TEXT("Private/")) ||
		Path.Contains(TEXT("..")) || Path.Contains(TEXT(":")) || Path.Contains(TEXT("\"")) ||
		Path.Contains(TEXT("\r")) || Path.Contains(TEXT("\n"))) return {};
	return Path;
}

}
FClingCppClass FClingScriptDocument::CppClass(const UClingScriptBlueprint& Asset,
	const FClingScriptDocument& Doc, const UClass* Parent)
{
	FClingCppClass Class;
	Class.AssetPath = Asset.GetPathName();
	Class.Type = FString(Parent->GetPrefixCPP()) + Asset.GetName();
	if (Asset.ConflictsWithNativeClassName() || !ClingScriptMethodEditor::IsMemberName(Class.Type))
		Class.Type = FString(Parent->GetPrefixCPP()) + TEXT("Script");
	Class.Base = BaseName(Parent);
	if (Parent->HasAnyClassFlags(CLASS_Native))
	{
		Class.BaseHeader = ParentInclude(*Parent);
		Class.NativePath = Parent->GetPathName();
	}
	else if (const auto* Script = Cast<UClingScriptBlueprintGeneratedClass>(Parent); Script && Script->GetCppLayout())
	{
		// Preserve Kismet's component/event slots in derived C++ objects. The
		// parent still owns them and the child must not initialize these bytes.
		Class.ParentTail = FMath::Max(0, Parent->GetStructureSize() - Script->GetCppLayout()->Size);
	}
	for (const auto& M : Doc.Members)
	{
		if (M.bMethod) continue;
		Class.Fields.Add({M.Name, M.Type, !M.bCppField, M.bCppField && M.bHasInitializer ? Doc.Content(M) : FString()});
	}
	return Class;
}
