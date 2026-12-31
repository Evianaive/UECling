#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingScriptBlueprint.h"
#include "Editor.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "Tests/AutomationEditorCommon.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"

namespace ClingScriptPlayTest
{
// This test intentionally goes through the normal Play button lifecycle.
// Do not call RestoreAccepted, compile, or open a script toolkit here.
struct FPlay : IAutomationLatentCommand
{
	FPlay(FAutomationTestBase& InTest, UClingScriptBlueprint* InPlayer, UClingScriptBlueprint* InWeapon)
		: Test(InTest), Player(InPlayer), Weapon(InWeapon) {}

	bool Update() override
	{
		UWorld* World = GEditor->PlayWorld;
		if (bWaitingForEnd)
		{
			if (!World) return true;
			if (FPlatformTime::Seconds() < Deadline) return false;
			Test.AddError(TEXT("PIE did not shut down."));
			return true;
		}
		if (!World || !World->HasBegunPlay())
		{
			if (FPlatformTime::Seconds() < Deadline) return false;
			if (World) GEditor->RequestEndPlayMap();
			Test.AddError(TEXT("PIE did not start."));
			return true;
		}
		Verify(*World);
		bWaitingForEnd = true;
		Deadline = FPlatformTime::Seconds() + 30.;
		GEditor->RequestEndPlayMap();
		return false;
	}

	void Verify(UWorld& World)
	{
		if (!Test.TestTrue(TEXT("Actual Play world"), World.WorldType == EWorldType::PIE) ||
			!Test.TestTrue(TEXT("PreBeginPIE restored both native implementations"),
				Player->HasCompiledMethod() && Weapon->HasCompiledMethod())) return;
		FActorSpawnParameters Spawn;
		Spawn.ObjectFlags = RF_Transient;
		Spawn.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		auto* P = World.SpawnActor<AActor>(Player->GeneratedClass, Spawn);
		auto* W = World.SpawnActor<AActor>(Weapon->GeneratedClass, Spawn);
		ON_SCOPE_EXIT
		{
			if (IsValid(P)) P->Destroy();
			if (IsValid(W)) W->Destroy();
		};
		if (!Test.TestTrue(TEXT("Two live PIE actors"), IsValid(P) && IsValid(W))) return;
		auto Execute = [&](AActor* Target, const TCHAR* Name, const TCHAR* Input, AActor* Other)
		{
			UFunction* Function = Target->FindFunction(FName(Name));
			if (!Function) return -1;
			auto* Peer = FindFProperty<FObjectProperty>(Function, FName(Input));
			auto* Return = CastField<FIntProperty>(Function->GetReturnProperty());
			if (!Peer || !Return || !Other->IsA(Peer->PropertyClass)) return -1;
			FStructOnScope Params(Function);
			Peer->SetObjectPropertyValue_InContainer(Params.GetStructMemory(), Other);
			Target->ProcessEvent(Function, Params.GetStructMemory());
			return Return->GetPropertyValue_InContainer(Params.GetStructMemory());
		};
		const int32 A = Execute(P, TEXT("Attack"), TEXT("Weapon"), W);
		const int32 B = Execute(W, TEXT("DamageFor"), TEXT("Player"), P);
		Test.TestEqual(TEXT("Attack in Play"), A, 27);
		Test.TestEqual(TEXT("Read modified weapon in Play"), B, 27);
		UE_LOG(LogTemp, Display, TEXT("ClingPlay world=%s attack=%d reverse=%d"), *World.GetName(), A, B);
	}

	FAutomationTestBase& Test;
	TStrongObjectPtr<UClingScriptBlueprint> Player;
	TStrongObjectPtr<UClingScriptBlueprint> Weapon;
	double Deadline = FPlatformTime::Seconds() + 120.;
	bool bWaitingForEnd = false;
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptPlayTest, "UECling.Play.ScriptBlueprint",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptPlayTest::RunTest(const FString&)
{
	FString Root;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")) ||
		!FParse::Value(FCommandLine::Get(), TEXT("ClingPlayFixture="), Root))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest -ClingPlayFixture=/Game/ClingCombat_... in a fresh Editor."));
		return true;
	}
	if (!GEditor || GEditor->PlayWorld || !Root.StartsWith(TEXT("/Game/ClingCombat_")) ||
		!FPackageName::IsValidLongPackageName(Root))
	{
		AddError(TEXT("Use an idle Editor and an isolated saved ClingPairSave fixture."));
		return false;
	}
	auto Load = [&](const FString& Name)
	{
		return LoadObject<UClingScriptBlueprint>(nullptr, *(Root / (Name + TEXT(".") + Name)));
	};
	auto* P = Load(TEXT("BP_ScriptPlayer"));
	auto* W = Load(TEXT("BP_ScriptWeapon"));
	if (!TestTrue(TEXT("Saved assets loaded with no executable bindings"), P && W &&
		!P->HasCompiledMethod() && !W->HasCompiledMethod())) return false;
	ADD_LATENT_AUTOMATION_COMMAND(FStartPIECommand(false));
	FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<ClingScriptPlayTest::FPlay>(*this, P, W));
	return true;
}
#endif
