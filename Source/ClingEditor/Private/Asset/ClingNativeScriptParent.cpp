#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "ClingScriptBlueprint.h"
#include "Components/ActorComponent.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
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
	for (const auto& Delegate : Doc.Delegates)
	{
		Class.DelegateDeclarations += Delegate.Declaration;
		auto& Frame = Class.DispatcherFrames.AddDefaulted_GetRef();
		Frame.Name = Delegate.Type;
		Frame.Type = TEXT("void");
		for (const auto& Input : Delegate.Inputs)
		{
			auto& Param = Frame.Parameters.AddDefaulted_GetRef();
			Param.Name = Input.Name;
			Param.Type = Input.Type;
		}
	}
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
		if (M.bCppVirtual) Class.Virtuals.Add(M);
		if (M.bMethod) continue;
		Class.Fields.Add({M.Name, M.Type, !M.bCppField, M.bCppField && M.bHasInitializer ? Doc.Content(M) : FString(), {}});
	}
	AppendComponentFields(Asset, Class);
	return Class;
}

void FClingScriptDocument::AppendComponentFields(const UClingScriptBlueprint& Asset, FClingCppClass& Class)
{
	// Mirror Kismet's own SCS variables. Inherited nodes are already members
	// of the declaring class. Never add a second FBPVariableDescription.
	if (!Asset.SimpleConstructionScript) return;
	TArray<FClingCppField> Components;
	TArray<FString> Headers;
	for (const USCS_Node* Node : Asset.SimpleConstructionScript->GetAllNodes())
	{
		const UClass* Type = Node ? Node->ComponentClass.Get() : nullptr;
		if (!Type || !Type->HasAnyClassFlags(CLASS_Native) || !Type->IsChildOf(UActorComponent::StaticClass())) continue;
		const FString Name = Node->GetVariableName().ToString();
		const FString CppType = FString(Type->GetPrefixCPP()) + Type->GetName();
		if (!ClingScriptMethodEditor::IsMemberName(Name) || !ClingScriptMethodEditor::IsMemberName(CppType)) continue;
		const FString Header = ParentInclude(*Type);
		if (Header.IsEmpty()) continue; // Unrepresentable nodes remain in Kismet's tail.
		Headers.AddUnique(Header);
		Components.Add({Name, TEXT("TObjectPtr<") + CppType + TEXT(">"), true, {}, Type->GetPathName()});
	}
	// Dragging a component to another attachment point need not change the ABI.
	Components.Sort([](const auto& A, const auto& B) { return A.Name < B.Name; });
	Headers.Sort();
	for (const auto& Header : Headers) Class.ComponentIncludes += TEXT("#include \"") + Header + TEXT("\"\n");
	Class.Fields.Append(MoveTemp(Components));
}

bool FClingScriptDocument::ComponentFieldsChanged(const UClingScriptBlueprint& Asset)
{
	const auto Layout = Asset.CompilationLayout();
	if (!Layout) return true;
	FClingCppClass Tree;
	AppendComponentFields(Asset, Tree);
	int32 Index = 0;
	for (const auto& Slot : Layout->Fields)
	{
		if (Slot.ComponentClassPath.IsEmpty()) continue;
		if (!Tree.Fields.IsValidIndex(Index)) return true;
		const auto& Field = Tree.Fields[Index++];
		if (Slot.ComponentClassPath != Field.ComponentClassPath ||
			!Slot.Name.ToString().Equals(Field.Name, ESearchCase::CaseSensitive)) return true;
	}
	return Index != Tree.Fields.Num();
}
