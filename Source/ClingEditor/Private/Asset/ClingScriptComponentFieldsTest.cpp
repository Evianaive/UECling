#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptCatalog.h"
#include "ClingScriptBlueprint.h"
#include "Components/SphereComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/World.h"
#include "GameFramework/Character.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/ScopeExit.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace ClingComponentTest
{
static UClingScriptBlueprint* Create(UClass* Parent, const TCHAR* Name)
{
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = Parent;
	return Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), Name),
		RF_Transactional | RF_Transient, nullptr, GWarn));
}

static AActor* Spawn(UClass* Class)
{
	FActorSpawnParameters Params;
	Params.ObjectFlags |= RF_Transient;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	auto* World = GEditor->GetEditorWorldContext().World();
	return World ? World->SpawnActor<AActor>(Class, Params) : nullptr;
}

static bool Build(FAutomationTestBase& Test, UClingScriptBlueprint& BP, const FString& Text)
{
	FClingScriptDocument::SetDraft(BP, Text);
	FString Error;
	if (FClingScriptDocument::Compile(BP, Error)) return true;
	Test.AddError(Error);
	return false;
}

static bool Slot(FAutomationTestBase& Test, const UClingScriptBlueprint& BP, FName Name, UClass* Type)
{
	const auto* Class = Cast<UClingScriptBlueprintGeneratedClass>(BP.GeneratedClass);
	const auto Layout = Class ? Class->GetCppLayout() : nullptr;
	const auto* P = FindFProperty<FObjectProperty>(Class, Name);
	const auto* Field = Layout ? Layout->Fields.FindByPredicate([&](const auto& F) { return F.Name == Name; }) : nullptr;
	if (!Test.TestTrue(*FString::Printf(TEXT("One Kismet and C++ slot for %s"), *Name.ToString()),
		Field && P && P->GetOwnerClass() == Class && P->PropertyClass == Type && Field->ComponentClassPath == Type->GetPathName() &&
		P->HasAllPropertyFlags(CPF_BlueprintVisible | CPF_NonTransactional) &&
		P->GetOffset_ForInternal() == Field->Offset && P->GetSize() == Field->Size && Field->Offset >= Layout->BaseSize &&
		Class->GetStructureSize() == Layout->Size && Class->UsesLayout(*Layout))) return false;
	Test.AddInfo(FString::Printf(TEXT("SCS %s::%s K2=%d C++=%d bytes=%d base=%d C++/UE=%d/%d"),
		*Class->GetName(), *Name.ToString(), P->GetOffset_ForInternal(), Field->Offset, Field->Size,
		Layout->BaseSize, Layout->Size, Class->GetStructureSize()));
	return true;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingComponentFieldsTest, "UECling.ScriptBlueprint.NativeComponents",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingComponentFieldsTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using namespace ClingComponentTest;
	TStrongObjectPtr<UClingScriptBlueprint> BP(Create(AActor::StaticClass(), TEXT("BP_Equipment")));
	if (!TestTrue(TEXT("Actor tree"), BP && BP->SimpleConstructionScript)) return false;
	const FString Root = TEXT(
		"UCLASS(Blueprintable)\nclass AEquipment : public AActor\n{\nGENERATED_BODY()\npublic:\n"
		"UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 Power = 11;\n"
		"int32 Count = 0;\n"
		"UFUNCTION(BlueprintCallable) int32 Evaluate(int32 Value) {\n"
		"  if (!DefaultSceneRoot || DefaultSceneRoot.Get() != GetRootComponent()) return -1;\n"
		"  return Power + Value + ++Count;\n}\n};");
	if (!Build(*this, *BP, Root) || !Slot(*this, *BP, TEXT("DefaultSceneRoot"), USceneComponent::StaticClass())) return false;
	int32 Result = 0;
	{
		auto* Actor = Spawn(BP->GeneratedClass);
		if (!Actor) return false;
		ON_SCOPE_EXIT { Actor->Destroy(); };
		if (!TestTrue(TEXT("Spawn writes the real default root"), BP->InvokeMethod(Actor, 1, Result) && Result == 13)) return false;
	}
	auto* SCS = BP->SimpleConstructionScript.Get();
	auto* Mesh = SCS->CreateNode(UStaticMeshComponent::StaticClass(), TEXT("WeaponMesh"));
	SCS->AddNode(Mesh);
	Mesh->AddChildNode(SCS->CreateNode(USphereComponent::StaticClass(), TEXT("HitSphere")));
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP.Get());
	const FString Doc = Root.Replace(TEXT("if (!DefaultSceneRoot || DefaultSceneRoot.Get() != GetRootComponent()) return -1;"),
		TEXT("if (!WeaponMesh || !HitSphere || HitSphere->GetAttachParent() != WeaponMesh.Get()) return -2;\n")
		TEXT("  this->WeaponMesh->SetVisibility(false);\n")
		TEXT("  HitSphere->SetSphereRadius(Value);"));
	if (!Build(*this, *BP, Doc) || !Slot(*this, *BP, TEXT("WeaponMesh"), UStaticMeshComponent::StaticClass()) ||
		!Slot(*this, *BP, TEXT("HitSphere"), USphereComponent::StaticClass())) return false;
	FClingScriptCatalog Catalog;
	Catalog.Refresh(*BP);
	const auto Fields = Catalog.Suggest(TEXT("this->Weap"), Doc, {}, false, {});
	const auto Functions = Catalog.Suggest(TEXT("HitSphere->SetSphereR"), Doc, {}, false, {});
	if (!TestTrue(TEXT("The fallback editor knows the tree, receiver and generated includes"),
		Fields.ContainsByPredicate([](const auto& S){ return S->Insert == TEXT("WeaponMesh") && S->Symbol.Header.IsEmpty(); }) &&
		Functions.ContainsByPredicate([](const auto& S){ return S->Insert == TEXT("SetSphereRadius()") && S->Symbol.Header.IsEmpty(); }) &&
		BP->PublishedScriptAPI.Contains(TEXT("WeaponMesh")))) return false;
	if (!TestEqual(TEXT("SCS variables are not duplicate script fields"), BP->NewVariables.Num(), 1)) return false;
	auto* Actor = Spawn(BP->GeneratedClass);
	if (!TestNotNull(TEXT("Spawn equipment"), Actor)) return false;
	ON_SCOPE_EXIT { if (IsValid(Actor)) Actor->Destroy(); };
	auto* Visible = Actor->FindComponentByClass<UStaticMeshComponent>();
	auto* Sphere = Actor->FindComponentByClass<USphereComponent>();
	if (!TestTrue(TEXT("Direct writes to both SCS components"), Visible && Visible->IsVisible() && Sphere &&
		BP->InvokeMethod(Actor, 27, Result) && Result == 39 && !Visible->IsVisible() && Sphere->GetUnscaledSphereRadius() == 27.f)) return false;
	const auto Layout = CastChecked<UClingScriptBlueprintGeneratedClass>(BP->GeneratedClass)->GetCppLayout();
	if (!Build(*this, *BP, Doc.Replace(TEXT("Power + Value"), TEXT("Power + 2 * Value")))) return false;
	return TestTrue(TEXT("Body rebind keeps the actor, SCS instance and ordinary C++ field"), IsValid(Actor) &&
		Layout == CastChecked<UClingScriptBlueprintGeneratedClass>(BP->GeneratedClass)->GetCppLayout() &&
		BP->InvokeMethod(Actor, 30, Result) && Result == 73 &&
		Sphere == Actor->FindComponentByClass<USphereComponent>() && Sphere->GetUnscaledSphereRadius() == 30.f);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingComponentInheritanceTest, "UECling.ScriptBlueprint.ComponentInheritance",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingComponentInheritanceTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using namespace ClingComponentTest;
	TStrongObjectPtr<UClingScriptBlueprint> Parent(Create(ACharacter::StaticClass(), TEXT("BP_Archer")));
	if (!Parent || !Parent->SimpleConstructionScript) return false;
	auto* Tree = Parent->SimpleConstructionScript.Get();
	Tree->AddNode(Tree->CreateNode(USphereComponent::StaticClass(), TEXT("RangeSphere")));
	const FString Doc = Parent->MethodDocument.Replace(TEXT("UCLASS()"), TEXT("UCLASS(Blueprintable)")).Replace(TEXT("};"), TEXT(
		"UFUNCTION(BlueprintCallable) int32 SetRange(int32 Radius) {\n"
		"  if (!RangeSphere) return -1;\n"
		"  RangeSphere->SetSphereRadius(Radius); return Radius;\n}\n};"));
	if (!Build(*this, *Parent, Doc) || !Slot(*this, *Parent, TEXT("RangeSphere"), USphereComponent::StaticClass())) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Create(Parent->GeneratedClass, TEXT("BP_Hunter")));
	if (!Child) return false;
	FClingMethodInterface API;
	FString Error;
	if (!FClingScriptDocument::ParentInterface(Child->ParentClass, API, Error)) { AddError(Error); return false; }
	if (!TestTrue(TEXT("The generated parent header exposes one typed component and no byte padding"),
		API.Header(true).Contains(TEXT("TObjectPtr<USphereComponent> RangeSphere;")) &&
		API.Header(true).Contains(TEXT("Components/SphereComponent.h")) &&
		!API.Header(true).Contains(TEXT("UEClingBlueprintTail_")))) return false;
	const FString Derived = Child->MethodDocument.Replace(TEXT("};"), TEXT(
		"int32 Bonus = 5;\n"
		"UFUNCTION(BlueprintCallable) int32 Evaluate(int32 Value) {\n"
		"  if (Super::SetRange(Value) != Value || !RangeSphere || !GetCapsuleComponent()) return -2;\n"
		"  return (int32)this->RangeSphere->GetUnscaledSphereRadius() + Bonus;\n}\n};"));
	if (!Build(*this, *Child, Derived)) return false;
	auto Check = [&]()
	{
		auto* Class = CastChecked<UClingScriptBlueprintGeneratedClass>(Child->GeneratedClass);
		auto L = Class->GetCppLayout();
		auto* P = FindFProperty<FObjectProperty>(Class, TEXT("RangeSphere"));
		if (!TestTrue(TEXT("Child starts after complete parent, with no duplicate slot"),
			P && P->GetOwnerClass() == Parent->GeneratedClass && L && L->Parent && !L->ParentTail &&
			L->Fields.Num() == 1 && L->Fields[0].Offset >= Parent->GeneratedClass->GetStructureSize() &&
			L->Parent->Fields[0].Offset >= int32(sizeof(ACharacter)) && Class->UsesLayout(*L))) return false;
		auto* Actor = Spawn(Class);
		if (!Actor) return false;
		ON_SCOPE_EXIT { Actor->Destroy(); };
		int32 Result = 0;
		if (!TestTrue(TEXT("Super and the child access the same live component"),
			Child->InvokeMethod(Actor, 42, Result) && Result == 47 && P->GetObjectPropertyValue_InContainer(Actor) ==
			Actor->FindComponentByClass<USphereComponent>())) return false;
		AddInfo(FString::Printf(TEXT("SCS Character=%d inherited=%d child=%d result=%d"),
			int32(sizeof(ACharacter)), P->GetOffset_ForInternal(), L->Fields[0].Offset, Result));
		return true;
	};
	if (!Check()) return false;
	// An added component needs a new layout even when the source is identical.
	Tree->AddNode(Tree->CreateNode(UStaticMeshComponent::StaticClass(), TEXT("ArrowMesh")));
	if (!TestTrue(TEXT("Tree-only addition detected"), FClingScriptDocument::ComponentFieldsChanged(*Parent)) ||
		!Build(*this, *Parent, Doc) || !Slot(*this, *Parent, TEXT("ArrowMesh"), UStaticMeshComponent::StaticClass()) ||
		!TestFalse(TEXT("Signature current after publishing"), FClingScriptDocument::ComponentFieldsChanged(*Parent))) return false;
	if (!Check()) return false;
	// No source change on the parent. Reject a component name already used
	// by the child before Kismet can rename the child's member.
	auto* Conflict = Tree->CreateNode(USphereComponent::StaticClass(), TEXT("Bonus"));
	Tree->AddNode(Conflict);
	FClingScriptDocument::SetDraft(*Parent, Doc);
	const bool bRejected = !FClingScriptDocument::Compile(*Parent, Error);
	Tree->RemoveNode(Conflict);
	return TestTrue(TEXT("The parent cannot shadow a child C++ member"), bRejected && Error.Contains(TEXT("Bonus")));
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingComponentMutationTest, "UECling.ScriptBlueprint.ComponentMutation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingComponentMutationTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using namespace ClingComponentTest;
	TStrongObjectPtr<UClingScriptBlueprint> BP(Create(AActor::StaticClass(), TEXT("BP_TreeEdit")));
	if (!BP || !BP->SimpleConstructionScript) return false;
	auto* Tree = BP->SimpleConstructionScript.Get();
	auto* Sphere = Tree->CreateNode(USphereComponent::StaticClass(), TEXT("Shape"));
	Tree->AddNode(Sphere);
	const FString Doc = BP->MethodDocument.Replace(TEXT("};"), TEXT(
		"UFUNCTION(BlueprintCallable) int32 Evaluate(int32 Value) {\n"
		"  if (!Shape) return -1;\n"
		"  Shape->SetSphereRadius(Value); return Value;\n}\n};"));
	if (!Build(*this, *BP, Doc) || !Slot(*this, *BP, TEXT("Shape"), USphereComponent::StaticClass())) return false;
	const auto Old = BP->CompilationLayout();
	FClingScriptDocument::SetDraft(*BP, Doc.Replace(TEXT("public:"), TEXT("public:\nint32 Shape;")));
	FString Detail;
	if (!TestTrue(TEXT("A duplicate script declaration is refused before publication"),
		!FClingScriptDocument::Compile(*BP, Detail) && Detail.Contains(TEXT("Shape")) && BP->CompilationLayout() == Old)) return false;
	FClingScriptDocument::DiscardDraft(*BP);
	Sphere->SetVariableName(TEXT("OldShape"));
	Tree->RemoveNode(Sphere);
	auto* Mesh = Tree->CreateNode(UStaticMeshComponent::StaticClass(), TEXT("Replacement"));
	Mesh->SetVariableName(TEXT("Shape"));
	Tree->AddNode(Mesh);
	auto Relink = [&]()
	{
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP.Get());
		FKismetEditorUtilities::CompileBlueprint(BP.Get(), EBlueprintCompileOptions::SkipSave);
		auto* Class = CastChecked<UClingScriptBlueprintGeneratedClass>(BP->GeneratedClass);
		if (!FClingScriptDocument::ComponentFieldsChanged(*BP) || Class->UsesLayout(*BP->CompilationLayout())) return false;
		auto* Actor = Spawn(Class);
		if (!Actor) return false;
		ON_SCOPE_EXIT { Actor->Destroy(); };
		int32 Result = 0;
		return !BP->InvokeMethod(Actor, 31, Result);
	};
	if (!TestTrue(TEXT("Kismet-only same-name, same-size retype disables the old binding"), Relink())) return false;
	const FString MeshDoc = Doc.Replace(TEXT("Shape->SetSphereRadius(Value)"), TEXT("Shape->SetVisibility(false)"));
	if (!Build(*this, *BP, MeshDoc) || !Slot(*this, *BP, TEXT("Shape"), UStaticMeshComponent::StaticClass())) return false;
	if (!TestTrue(TEXT("Same pointer bytes cannot authorize an old typed read"),
		BP->CompilationLayout()->Size == Old->Size && !BP->CompilationLayout()->Matches(*Old))) return false;
	Mesh->SetVariableName(TEXT("WeaponMesh"));
	if (!TestTrue(TEXT("Renaming the SCS variable disables the old declaration"), Relink())) return false;
	if (!Build(*this, *BP, MeshDoc.Replace(TEXT("Shape"), TEXT("WeaponMesh"))) ||
		!Slot(*this, *BP, TEXT("WeaponMesh"), UStaticMeshComponent::StaticClass())) return false;
	Tree->RemoveNode(Mesh);
	if (!TestTrue(TEXT("Removing the node disables the old declaration"), Relink())) return false;
	const FString Empty = BP->MethodDocument.Replace(TEXT("WeaponMesh"), TEXT("DefaultSceneRoot"));
	if (!Build(*this, *BP, Empty) || !Slot(*this, *BP, TEXT("DefaultSceneRoot"), USceneComponent::StaticClass())) return false;
	return TestNull(TEXT("No removed property in K2"), FindFProperty<FProperty>(BP->GeneratedClass, TEXT("WeaponMesh")));
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingUnmappedComponentTest, "UECling.ScriptBlueprint.UnmappedComponent",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingUnmappedComponentTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using namespace ClingComponentTest;
	TStrongObjectPtr<UClingScriptBlueprint> Base(Create(AActor::StaticClass(), TEXT("BP_ReservedName")));
	if (!Base || !Base->SimpleConstructionScript) return false;
	auto* Tree = Base->SimpleConstructionScript.Get();
	// UECling-prefixed names are valid SCS variables but reserved by our C++ generator.
	Tree->AddNode(Tree->CreateNode(USphereComponent::StaticClass(), TEXT("UEClingReserved")));
	const FString Doc = Base->MethodDocument.Replace(TEXT("UCLASS()"), TEXT("UCLASS(Blueprintable)"));
	if (!Build(*this, *Base, Doc)) return false;
	auto* P = FindFProperty<FObjectProperty>(Base->GeneratedClass, TEXT("UEClingReserved"));
	const auto L = Base->CompilationLayout();
	if (!TestTrue(TEXT("Unmapped component is still owned by Kismet"), P && L && L->Fields.IsEmpty() &&
		P->GetOffset_ForInternal() >= L->Size && Base->GeneratedClass->GetStructureSize() >= L->Size + P->GetSize())) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Create(Base->GeneratedClass, TEXT("BP_WithTail")));
	if (!Child || !Build(*this, *Child, Child->MethodDocument.Replace(TEXT("};"), TEXT(
		"int32 Counter = 100;\n"
		"UFUNCTION(BlueprintCallable) int32 Evaluate(int32 Value) { Counter += Value; return Counter; }\n};")))) return false;
	auto* Actor = Spawn(Child->GeneratedClass);
	if (!Actor) return false;
	ON_SCOPE_EXIT { Actor->Destroy(); };
	const auto Sub = Child->CompilationLayout();
	int32 Result = 0;
	return TestTrue(TEXT("Child writes do not overwrite the Kismet tail"), Sub && Sub->ParentTail >= P->GetSize() &&
		Sub->Fields.Num() == 1 && Sub->Fields[0].Offset >= Base->GeneratedClass->GetStructureSize() &&
		Child->InvokeMethod(Actor, 9, Result) && Result == 109 && Actor->GetRootComponent() &&
		P->GetObjectPropertyValue_InContainer(Actor) == Actor->GetRootComponent());
}

#endif
