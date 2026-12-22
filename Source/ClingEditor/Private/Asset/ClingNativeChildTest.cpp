#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingTypedScriptEditor.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptBlueprint.h"
#include "Editor.h"
#include "EdGraph/EdGraph.h"
#include "Engine/ObjectReferencer.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/PlatformTime.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/SavePackage.h"
#include "UObject/Script.h"
#include "UObject/StructOnScope.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace ClingNativeChildTest
{
static int32 Read(UObject* Object, FName Name)
{
	auto* Value = Object ? FindFProperty<FIntProperty>(Object->GetClass(), Name) : nullptr;
	return Value ? Value->GetPropertyValue_InContainer(Object) : MIN_int32;
}

static bool Set(UObject* Object, FName Name, int32 Value)
{
	auto* Field = Object ? FindFProperty<FIntProperty>(Object->GetClass(), Name) : nullptr;
	if (!Field) return false;
	Field->SetPropertyValue_InContainer(Object, Value);
	return true;
}

static int32 Invoke(UObject* Self, UFunction* Method, FName Input, UObject* Other, bool bWithBonus)
{
	if (!Self || !Other || !Method || Method->NumParms != (bWithBonus ? 3 : 2)) return -1;
	auto* Arg = FindFProperty<FObjectPropertyBase>(Method, Input);
	auto* Bonus = FindFProperty<FIntProperty>(Method, TEXT("Bonus"));
	auto* Result = CastField<FIntProperty>(Method->GetReturnProperty());
	if (!Arg || !Arg->HasAnyPropertyFlags(CPF_Parm) || !Other->IsA(Arg->PropertyClass) ||
		(bWithBonus && (!Bonus || !Bonus->HasAnyPropertyFlags(CPF_Parm))) || !Result) return -1;
	FStructOnScope Scope(Method);
	uint8* Frame = Scope.GetStructMemory();
	Arg->SetObjectPropertyValue_InContainer(Frame, Other);
	if (bWithBonus) Bonus->SetPropertyValue_InContainer(Frame, 4);
	FEditorScriptExecutionGuard Guard;
	Self->ProcessEvent(Method, Frame);
	return Result->GetPropertyValue_InContainer(Frame);
}

static UClingScriptBlueprint* Create(UClass* Parent, const FString& Package)
{
	if (FPackageName::DoesPackageExist(Package) || FindPackage(nullptr, *Package)) return nullptr;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = Parent;
	return Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		CreatePackage(*Package), FName(*FPackageName::GetShortName(Package)), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
}

// Only the two reviewed fixtures from ClingScriptPairTest. Both methods have
// already been ported to C++ in examples/NativeConfig. Do not use on user assets.
static bool ReparentExample(UClingScriptBlueprint& BP, UClass* Parent, FName Name, int32 Value, const FString& Header,
	FName First, FName Second)
{
	if (!BP.bNativeMethod || BP.bHasMethodDraft || BP.ParentClass != AActor::StaticClass() ||
		BP.NewVariables.Num() != 1 || BP.NewVariables[0].VarName != Name ||
		!BP.GeneratedClass || Read(BP.GeneratedClass->GetDefaultObject(), Name) != Value ||
		!FindFProperty<FIntProperty>(Parent, Name) || !Parent->FindFunctionByName(First) || !Parent->FindFunctionByName(Second))
		return false;
	TArray<UEdGraph*> Remove;
	for (UEdGraph* Graph : BP.FunctionGraphs)
		if (Graph && (Graph->GetFName() == First || Graph->GetFName() == Second)) Remove.Add(Graph);
	if (Remove.Num() != 2) return false;
	for (UEdGraph* Graph : Remove) FBlueprintEditorUtils::RemoveGraph(&BP, Graph, EGraphRemoveFlags::None);
	BP.NewVariables.Reset();
	BP.MethodDocument.Reset();
	BP.MethodDraft.Reset();
	BP.MethodRevision.Invalidate();
	BP.SourceCode.Reset();
	BP.bNativeMethod = false;
	BP.NativeScriptHeader = Header;
	BP.ParentClass = Parent;
	FBlueprintEditorUtils::RefreshAllNodes(&BP);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&BP);
	FKismetEditorUtilities::CompileBlueprint(&BP, EBlueprintCompileOptions::SkipGarbageCollection);
	return BP.Status != BS_Error && BP.GeneratedClass && BP.GeneratedClass->GetSuperClass() == Parent &&
		Set(BP.GeneratedClass->GetDefaultObject(), Name, Value);
}

static bool SaveCopy(UObject& Asset, const FString& Target)
{
	const FString Out = (Target / Asset.GetName()) + TEXT(".uasset");
	if (FPaths::FileExists(Out)) return false;
	FSavePackageArgs Args;
	Args.TopLevelFlags = RF_Public | RF_Standalone;
	Args.SaveFlags = SAVE_KeepDirty;
	return UPackage::SavePackage(Asset.GetOutermost(), &Asset, *Out, Args);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativeChildTest, "UECling.FileScripts.NativeChild",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativeChildTest::RunTest(const FString&)
{
	using namespace ClingNativeChildTest;
	FString Root;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingNativePair="), Root))
	{
		AddInfo(TEXT("Use -ClingNativePair=/Game/ClingCombat_... in a disposable NativeConfig fixture."));
		return true;
	}
	const bool bConvert = FParse::Param(FCommandLine::Get(), TEXT("ClingNativeCopy"));
	if (!FApp::IsUnattended() || !Root.StartsWith(TEXT("/Game/ClingCombat_")) ||
		!FPackageName::IsValidLongPackageName(Root) || (bConvert && !FParse::Param(FCommandLine::Get(), TEXT("NoClingMethodRestore"))))
	{
		AddError(TEXT("Expected an unattended ClingCombat fixture. For conversion, also disable legacy method restore."));
		return false;
	}
	const FString Package = ClingFileScripts::GetStartupPackage().ToString();
	auto Native = [&](const TCHAR* Type) { return ClingFileScripts::FindLatestClass(Package + TEXT(".") + Type); };
	UClass* P = Native(TEXT("ScriptPlayer"));
	UClass* W = Native(TEXT("ScriptWeapon"));
	if (!TestTrue(TEXT("Both file classes are canonical"), P && W && P->GetOutermost()->GetName() == Package &&
			W->GetOutermost()->GetName() == Package && Read(W->GetDefaultObject(), TEXT("Power")) == 10)) return false;
	auto Get = [&](const FString& Name)
	{
		return LoadObject<UClingScriptBlueprint>(nullptr, *((Root / Name) + TEXT(".") + Name));
	};
	const FString LegacyPath = Root / TEXT("LegacyReferences");
	UClass* Referencer = FindObjectSafe<UClass>(nullptr, TEXT("/Script/Engine.ObjectReferencer"));
	if (!TestNotNull(TEXT("External reference class"), Referencer)) return false;
	// On reload, let the pre-migration hard references resolve first.
	TStrongObjectPtr<UObject> LoadedRefs(bConvert ? nullptr :
		StaticLoadObject(Referencer, nullptr, *(LegacyPath + TEXT(".LegacyReferences"))));
	TStrongObjectPtr<UClingScriptBlueprint> Player(Get(TEXT("BP_ScriptPlayer")));
	TStrongObjectPtr<UClingScriptBlueprint> Weapon(Get(TEXT("BP_ScriptWeapon")));
	if (!TestTrue(TEXT("Both original asset paths"), Player.IsValid() && Weapon.IsValid())) return false;
	if (!bConvert)
	{
		auto* Refs = static_cast<UObjectReferencer*>(LoadedRefs.Get());
		if (!TestTrue(TEXT("Earlier hard references resolve to the current generated classes"),
			Refs && Refs->ReferencedObjects.Num() == 2 && Player->GeneratedClass && Weapon->GeneratedClass &&
			Refs->ReferencedObjects[0] == Player->GeneratedClass.Get() &&
			Refs->ReferencedObjects[1] == Weapon->GeneratedClass.Get())) return false;
		AddInfo(TEXT("NATIVE_CHILD original_hard_references=2"));
	}
	TStrongObjectPtr<UClingScriptBlueprint> Extra(bConvert ? Create(W, Root / TEXT("BP_StrongWeapon")) : Get(TEXT("BP_StrongWeapon")));
	if (!TestTrue(TEXT("Native child created"), Extra.IsValid() && Extra->GeneratedClass && Extra->NativeScriptHeader == TEXT("Scripts/ScriptWeapon.h"))) return false;
	const FString Target = FPaths::ProjectSavedDir() / TEXT("UECling/NativePreview") /
		FGuid::NewGuid().ToString(EGuidFormats::Digits) / Root.RightChop(6);
	if (bConvert)
	{
		// Freeze a real external package before either legacy class changes.
		if (!TestTrue(TEXT("New reference package"), Player->GeneratedClass && Weapon->GeneratedClass &&
			!FPackageName::DoesPackageExist(LegacyPath) && !FindPackage(nullptr, *LegacyPath) &&
			IFileManager::Get().MakeDirectory(*Target, true))) return false;
		auto* Refs = static_cast<UObjectReferencer*>(NewObject<UObject>(CreatePackage(*LegacyPath), Referencer,
			TEXT("LegacyReferences"), RF_Public | RF_Standalone));
		Refs->ReferencedObjects.Add(Player->GeneratedClass.Get());
		Refs->ReferencedObjects.Add(Weapon->GeneratedClass.Get());
		if (!TestTrue(TEXT("Save the original hard references"), SaveCopy(*Refs, Target))) return false;
		if (!TestTrue(TEXT("Existing player moves its methods to the new parent"),
			ReparentExample(*Player, P, TEXT("Strength"), 3, TEXT("Scripts/ScriptPlayer.h"), TEXT("Attack"), TEXT("GetAttackBonus"))) ||
			!TestTrue(TEXT("Existing weapon retains its authored value"),
			ReparentExample(*Weapon, W, TEXT("Power"), 20, TEXT("Scripts/ScriptWeapon.h"), TEXT("DamageFor"), TEXT("CalculateDamage")))) return false;
	}
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!TestNotNull(TEXT("Asset editor subsystem"), Editors)) return false;
	for (auto* BP : {Player.Get(), Weapon.Get(), Extra.Get()})
	{
		UClass* Parent = BP == Player.Get() ? P : W;
		if (!TestTrue(TEXT("Generated class identity and single source of truth"),
				Cast<UClingScriptBlueprintGeneratedClass>(BP->GeneratedClass) && BP->GeneratedClass->GetSuperClass() == Parent &&
				BP->GeneratedClass->GetPathName() == BP->GetPathName() + TEXT("_C") &&
				BP->NewVariables.IsEmpty() && !BP->bNativeMethod && !BP->NativeScriptHeader.IsEmpty() &&
				BP->SourceCode.IsEmpty() && BP->MethodDocument.IsEmpty() && !BP->HasCompiledMethod())) return false;
		const FString Base = BP->NativeScriptHeader.LeftChop(2);
		if (!TestTrue(TEXT("Open through the registered asset action"),
			Editors->OpenEditorForAsset(BP, EToolkitMode::Standalone, nullptr, false))) return false;
		ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(BP); };
		auto* Instance = Editors->FindEditorForAsset(BP, false);
		if (!TestTrue(TEXT("Actor configuration opens with native components"),
			Instance && Instance->GetEditorName() == TEXT("ClingActorScriptEditor"))) return false;
		auto* Toolkit = static_cast<FClingActorScriptEditor*>(Instance);
		if (!TestTrue(TEXT("Components mode has no graph workflow"), Toolkit->GetSubobjectEditor().IsValid() &&
			Toolkit->GetSubobjectViewport().IsValid() && !Toolkit->IsInAScriptingMode())) return false;
		auto* Editor = &Toolkit->GetSourcePane();
		if (bConvert)
		{
			auto* Prop = FindFProperty<FIntProperty>(BP->GeneratedClass, BP == Player.Get() ? TEXT("Strength") : TEXT("Power"));
			if (BP == Extra.Get())
				TestTrue(TEXT("Author new default"), Set(BP->GeneratedClass->GetDefaultObject(), TEXT("Power"), 25));
			Editor->OnDefaultsChanged(FPropertyChangedEvent(Prop, EPropertyChangeType::ValueSet));
		}
		const bool bOpened = Editor->NativeChild == BP && Editor->SourceEditor.IsValid() &&
			Editor->Sources.Num() == 2 && Editor->Sources[0].RelativePath == Base + TEXT(".h") &&
			Editor->Sources[1].RelativePath == Base + TEXT(".cpp");
		if (!TestTrue(TEXT("Native editor opens project files first"), bOpened)) return false;
		if (Editor->bAutomaticSources)
		{
			const FString Other = BP == Player.Get() ? Weapon->NativeScriptHeader : Player->NativeScriptHeader;
			TestTrue(TEXT("Other scripts open on demand"), Editor->FindSource(Other) == INDEX_NONE &&
				Editor->FindOrLoadSource(Other) == 2 && !Editor->HasSourceEdits());
		}
	}
	AddInfo(TEXT("NATIVE_CHILD asset_editors=3 shared_cpp=1"));
	UFunction* Attack = Player->GeneratedClass->FindFunctionByName(TEXT("Attack"));
	UFunction* Damage = Weapon->GeneratedClass->FindFunctionByName(TEXT("DamageFor"));
	auto* Field = FindFProperty<FIntProperty>(Weapon->GeneratedClass, TEXT("Power"));
	if (!TestTrue(TEXT("Functions and property have native owners"), Attack && Damage && Field && Attack->GetOuter() == P &&
			Damage->GetOuter() == W && Field->GetOwnerClass() == W && Attack->HasAnyFunctionFlags(FUNC_Native))) return false;

	UWorld* World = GEditor->GetEditorWorldContext().World();
	if (!TestNotNull(TEXT("Editor world"), World)) return false;
	FActorSpawnParameters Params;
	Params.ObjectFlags = RF_Transient;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	auto Spawn = [&](UClass* Class) { return World->SpawnActor<AActor>(Class, FTransform::Identity, Params); };
	AActor* User = Spawn(Player->GeneratedClass);
	AActor* Sword = Spawn(Weapon->GeneratedClass);
	AActor* Strong = Spawn(Extra->GeneratedClass);
	AActor* Plain = Spawn(W);
	const int32 OldPower = Read(Sword, TEXT("Power"));
	const int32 ConfigPower = Read(Strong, TEXT("Power"));
	const int32 DefaultPower = Read(Plain, TEXT("Power"));
	const int32 Hit = Invoke(User, Attack, TEXT("Weapon"), Sword, true);
	const int32 Query = Invoke(Sword, Damage, TEXT("Player"), User, false);
	AddInfo(FString::Printf(TEXT("NATIVE_CHILD copy=%d native=%d existing=%d configured=%d attack=%d reverse=%d player=%s weapon=%s"),
		bConvert, DefaultPower, OldPower, ConfigPower, Hit, Query, *P->GetPathName(), *W->GetPathName()));
	const bool bValid = TestTrue(TEXT("Independent defaults and reciprocal calls"),
		DefaultPower == 10 && OldPower == 20 && ConfigPower == 25 && Hit == 31 && Query == 27);
	const bool bLive = bValid && !bConvert && FParse::Param(FCommandLine::Get(), TEXT("ClingNativeLive"));
	if (Plain) World->DestroyActor(Plain);
	if (!bLive)
	{
		for (AActor* Instance : {User, Sword, Strong}) if (Instance) World->DestroyActor(Instance);
		if (!bValid) return false;
	}
	else
	{
		// Opt-in, unattended fixture only. Retain the actual instances and
		// UFunctions through an edit, a rejected build and a restored source.
		auto Toolkit = MakeShared<FClingActorScriptEditor>();
		Toolkit->Init(EToolkitMode::Standalone, nullptr, Extra.Get());
		auto* Editor = &Toolkit->GetSourcePane();
		const int32 Index = Editor->FindSource(TEXT("Scripts/ScriptWeapon.cpp"));
		const auto Close = [Toolkit, Hero = TWeakObjectPtr<AActor>(User), Old = TWeakObjectPtr<AActor>(Sword),
			Newer = TWeakObjectPtr<AActor>(Strong)]
		{
			Toolkit->CloseWindow(EAssetEditorCloseReason::AssetEditorHostClosed);
			for (auto Instance : {Hero, Old, Newer}) if (Instance.IsValid()) Instance->Destroy();
		};
		const FString Initial = ClingFileScripts::GetStatus().ActiveGeneration;
		if (!TestTrue(TEXT("Dedicated NativeConfig implementation"), Index != INDEX_NONE && !Initial.IsEmpty() &&
			Editor->Sources[Index].Text.Contains(TEXT("return Power + Bonus;"))))
		{
			Close();
			return false;
		}
		const FString Original = Editor->Sources[Index].Text;
		const FString Edited = Original.Replace(TEXT("return Power + Bonus;"), TEXT("return Power + Bonus + 100;"));
		const FString Invalid = Edited + TEXT("\n#error ExpectedNativeChildFailure\n");
		auto Save = [Editor, Index](const FString& Expected, const FString& Text)
		{
			auto& Source = Editor->Sources[Index];
			if (Source.IsModified() || !Source.Text.Equals(Expected, ESearchCase::CaseSensitive)) return false;
			Source.Text = Text;
			if (Editor->SaveSourceEdits()) return true;
			Source.Text = Source.SavedText;
			return false;
		};
		if (!TestTrue(TEXT("Save shared implementation through the child editor"), Save(Original, Edited)))
		{
			Close();
			return false;
		}
		AddCommand(new FFunctionLatentCommand([this, Save, Close, Initial, Edited, Invalid, Original,
			Hero = TWeakObjectPtr<AActor>(User), Old = TWeakObjectPtr<AActor>(Sword), Newer = TWeakObjectPtr<AActor>(Strong),
			Method = TWeakObjectPtr<UFunction>(Damage), Cross = TWeakObjectPtr<UFunction>(Attack),
			Step = 0, Active = FString(), Deadline = FPlatformTime::Seconds() + 120.]() mutable
		{
			const auto State = ClingFileScripts::GetStatus();
			const bool bRejected = Step == 1;
			const bool bReady = bRejected ? State.Phase == TEXT("build_failed") :
				State.Phase == TEXT("active") && !State.ActiveGeneration.IsEmpty() &&
				State.ActiveGeneration != (Step == 0 ? Initial : Active);
			if (!bReady && FPlatformTime::Seconds() < Deadline && !State.Phase.EndsWith(TEXT("failed")) &&
				!State.Phase.EndsWith(TEXT("required"))) return false;
			const bool bGeneration = bReady && (!bRejected || (State.ActiveGeneration == Active &&
				State.Diagnostics.ContainsByPredicate([](const auto& D) { return D.Message.Contains(TEXT("ExpectedNativeChildFailure")); })));
			const int32 Offset = Step < 2 ? 100 : 0;
			const int32 CrossResult = Invoke(Hero.Get(), Cross.Get(), TEXT("Weapon"), Old.Get(), true);
			const int32 First = Invoke(Old.Get(), Method.Get(), TEXT("Player"), Hero.Get(), false);
			const int32 Second = Invoke(Newer.Get(), Method.Get(), TEXT("Player"), Hero.Get(), false);
			AddInfo(FString::Printf(TEXT("NATIVE_EDIT step=%d phase=%s active=%s cross=%d first=%d second=%d"),
				Step, *State.Phase, *State.ActiveGeneration, CrossResult, First, Second));
			const bool bOK = TestTrue(TEXT("Same live instances and function handles observe the last successful implementation"),
				bGeneration && CrossResult == 32 + Step + Offset && First == 28 + Step + Offset && Second == 31 + Offset);
			if (Step == 0) Active = State.ActiveGeneration;
			if (Step < 2)
			{
				const FString& Before = Step == 0 ? Edited : Invalid;
				const FString& After = Step == 0 && bOK ? Invalid : Original;
				if (TestTrue(TEXT("Save the next fixture version"), Save(Before, After)) && bOK)
				{
					++Step;
					return false;
				}
			}
			Close();
			return true;
		}));
	}
	if (!bConvert) return true;
	AddInfo(TEXT("Native preview: ") + Target);
	return TestTrue(TEXT("Write copies outside Content"), SaveCopy(*Player, Target) && SaveCopy(*Weapon, Target) && SaveCopy(*Extra, Target));
}
#endif
