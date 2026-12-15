#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingFileScriptWorkspace.h"
#include "Components/ActorComponent.h"
#include "Editor.h"
#include "Engine/Blueprint.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/PlatformTime.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/ScopeExit.h"
#include "UObject/Script.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingActorBlueprintTest, "UECling.TypedScriptAssets.ActorBlueprint",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingActorBlueprintTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestActorSources")))
	{
		AddInfo(TEXT("Use -UEClingTestActorSources with the unmodified ActorAndNative example in a test project."));
		return true;
	}

	const double Deadline = FPlatformTime::Seconds() + 300.0;
	AddCommand(new FFunctionLatentCommand([this, Deadline]()
	{
		const auto Status = ClingFileScripts::GetStatus();
		if (Status.Phase != TEXT("active"))
		{
			if (FPlatformTime::Seconds() < Deadline && (Status.Phase == TEXT("queued") || Status.Phase == TEXT("building")))
			{
				return false;
			}
			AddError(Status.Message + TEXT(" ") + Status.LogPath);
			return true;
		}
		const FString Package = FString::Printf(TEXT("/Script/%sScripts."), FApp::GetProjectName());
		UClass* Parent = FindObject<UClass>(nullptr, *(Package + TEXT("ScriptScoreBoard")));
		if (!TestTrue(TEXT("Script Actor parent"), Parent && Parent->IsChildOf(AActor::StaticClass()) &&
			FKismetEditorUtilities::CanCreateBlueprintOfClass(Parent))) return true;

		const FName Name = MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("ClingScoreChild"));
		UBlueprint* BP = FKismetEditorUtilities::CreateBlueprint(Parent, GetTransientPackage(), Name, BPTYPE_Normal);
		if (!TestTrue(TEXT("Generated Blueprint child"), BP && BP->Status != BS_Error &&
			BP->GeneratedClass && BP->GeneratedClass->GetSuperClass() == Parent)) return true;

		UWorld* World = GEditor->GetEditorWorldContext().World();
		if (!TestNotNull(TEXT("Editor world"), World)) return true;
		FActorSpawnParameters Params;
		Params.ObjectFlags = RF_Transient;
		Params.bTemporaryEditorActor = true;
		Params.bHideFromSceneOutliner = true;
		AActor* Child = World->SpawnActor(BP->GeneratedClass, &FTransform::Identity, Params);
		if (!TestNotNull(TEXT("Spawned Blueprint child"), Child)) return true;
		ON_SCOPE_EXIT { TestTrue(TEXT("Destroy transient child"), World->DestroyActor(Child, false, false)); };

		const FObjectPropertyBase* Score = FindFProperty<FObjectPropertyBase>(Parent, TEXT("Score"));
		auto* Component = Score ? Cast<UActorComponent>(Score->GetObjectPropertyValue_InContainer(Child)) : nullptr;
		if (!TestTrue(TEXT("Native default subobject"), Component && Component->GetOwner() == Child)) return true;
		UFunction* Award = Child->FindFunction(TEXT("Award"));
		if (!TestTrue(TEXT("Inherited reflected function"), Award && Award->HasAllFunctionFlags(FUNC_BlueprintCallable | FUNC_Native)))
			return true;

		const auto* Points = FindFProperty<FIntProperty>(Award, TEXT("Points"));
		const auto* Result = CastField<FIntProperty>(Award->GetReturnProperty());
		if (!TestTrue(TEXT("Award signature"), Points && Result)) return true;
		auto CallAward = [&](int32 Input)
		{
			FStructOnScope Args(Award);
			Points->SetPropertyValue_InContainer(Args.GetStructMemory(), Input);
			FEditorScriptExecutionGuard Guard;
			Child->ProcessEvent(Award, Args.GetStructMemory());
			return Result->GetPropertyValue_InContainer(Args.GetStructMemory());
		};
		TestEqual(TEXT("First award"), CallAward(2), 5);
		TestEqual(TEXT("C++ ledger retained the first value"), CallAward(3), 12);
		const auto* Summary = FindFProperty<FStructProperty>(Component->GetClass(), TEXT("Summary"));
		const auto* Total = Summary ? FindFProperty<FIntProperty>(Summary->Struct, TEXT("Total")) : nullptr;
		if (TestNotNull(TEXT("Reflected summary"), Total))
		{
			TestEqual(TEXT("Blueprint-visible value"), Total->GetPropertyValue_InContainer(
				Summary->ContainerPtrToValuePtr<void>(Component)), 12);
		}
		return true;
	}));
	return true;
}

#endif
