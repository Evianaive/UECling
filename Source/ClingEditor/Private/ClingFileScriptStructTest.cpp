#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "ClingFileScriptWorkspace.h"

#include "Asset/ClingTypedScriptAsset.h"
#include "Asset/ClingTypedScriptFactory.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"

namespace
{
struct FClingStructOnlyState
{
	FString File;
	FString Source;
	FString Modified;
	FString Path;
	FString Generation;
	FDelegateHandle Notification;
	TWeakObjectPtr<UScriptStruct> Published;
	TUniquePtr<FStructOnScope> Original;
	double Deadline = 0.;
	bool bWrote = false;

	void OnRegistered()
	{
		Published = ClingFileScripts::FindLatestStruct(Path);
	}

	bool Finish(FAutomationTestBase& Test)
	{
		ClingFileScripts::OnReflectionChanged().Remove(Notification);
		if (bWrote)
		{
			FString Text;
			if (!FFileHelper::LoadFileToString(Text, *File) || Text != Modified ||
				!FFileHelper::SaveStringToFile(Source, *File, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				Test.AddError(TEXT("Could not restore the disposable struct fixture. Check concurrent changes."));
			}
			bWrote = false;
		}
		Original.Reset();
		return true;
	}

	bool Poll(FAutomationTestBase& Test)
	{
		const auto& Latest = ClingFileScripts::GetLatestReflection();
		if (FPlatformTime::Seconds() > Deadline)
		{
			Test.AddError(FString::Printf(TEXT("Timed out waiting for reflected struct. %s"), *ClingFileScripts::GetStatus().Message));
			return Finish(Test);
		}
		if (Latest.Generation.IsEmpty() || Latest.Generation == Generation)
		{
			return false;
		}
		Test.TestTrue(TEXT("No synthetic UClass"), Latest.Classes.IsEmpty() && Latest.Structs.Num() == 1);
		UScriptStruct* Type = ClingFileScripts::FindLatestStruct(Path);
		if (!Test.TestNotNull(TEXT("FindLatestStruct resolves the declared path"), Type))
		{
			return Finish(Test);
		}
		const FFloatProperty* Radius = FindFProperty<FFloatProperty>(Type, TEXT("Radius"));
		if (!Test.TestNotNull(TEXT("Radius reflected"), Radius))
		{
			return Finish(Test);
		}
		if (!Original)
		{
			Original = MakeUnique<FStructOnScope>(Type);
			Test.TestTrue(TEXT("First struct uses its canonical path"), Type->GetPathName() == Path);
			Test.TestEqual(TEXT("Native initial value"), Radius->GetPropertyValue_InContainer(Original->GetStructMemory()), 6.25f);
			Radius->SetPropertyValue_InContainer(Original->GetStructMemory(), 197.0f);
			Generation = Latest.Generation;
			if (!Test.TestTrue(TEXT("Edit the isolated header"),
				FFileHelper::SaveStringToFile(Modified, *File, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM)))
			{
				return Finish(Test);
			}
			bWrote = true;
			return false;
		}
		FStructOnScope Current(Type);
		Test.TestTrue(TEXT("A plain C++ listener can resolve the new struct during notification"), Published.Get() == Type);
		Test.TestTrue(TEXT("The active asset path is still the original struct"),
			FindObjectSafe<UScriptStruct>(nullptr, *Path) == Original->GetStruct());
		Test.TestTrue(TEXT("Both versions are valid at once"), Type != Original->GetStruct() &&
			Type->GetStructureSize() > Original->GetStruct()->GetStructureSize());
		Test.TestEqual(TEXT("Updated default"), Radius->GetPropertyValue_InContainer(Current.GetStructMemory()), 17.5f);
		if (const FStrProperty* Extra = FindFProperty<FStrProperty>(Type, TEXT("Extra")))
		{
			Test.TestEqual(TEXT("New nontrivial field"), Extra->GetPropertyValue_InContainer(Current.GetStructMemory()), FString(TEXT("version two")));
		}
		else
		{
			Test.AddError(TEXT("Missing new string field"));
		}
		const FFloatProperty* Before = FindFProperty<FFloatProperty>(Original->GetStruct(), TEXT("Radius"));
		Test.TestTrue(TEXT("The old instance is intact"), Before &&
			Before->GetPropertyValue_InContainer(Original->GetStructMemory()) == 197.0f);
		Test.AddInfo(FString::Printf(TEXT("Struct paths %s -> %s, bytes %d -> %d, old=197, new=17.5"),
			*Path, *Type->GetPathName(), Original->GetStruct()->GetStructureSize(), Type->GetStructureSize()));
		return Finish(Test);
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingFileScriptStructTest, "UECling.FileScripts.StructOnly",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingFileScriptStructTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestStructOnly")))
	{
		AddInfo(TEXT("Use -UEClingTestStructOnly in a disposable header-only project."));
		return true;
	}
	const auto State = MakeShared<FClingStructOnlyState>();
	State->File = FPaths::ProjectDir() / TEXT("Scripts/ScriptStructOnly.h");
	State->Path = FString::Printf(TEXT("/Script/%sScripts.ScriptStructOnly"), FApp::GetProjectName());
	if (!FFileHelper::LoadFileToString(State->Source, *State->File) ||
		!State->Source.Contains(TEXT("// UECling disposable struct fixture")) ||
		!State->Source.Contains(TEXT("float Radius = 6.25f;")))
	{
		AddError(TEXT("Expected an isolated ScriptStructOnly.h fixture."));
		return false;
	}
	State->Modified = State->Source.Replace(TEXT("float Radius = 6.25f;"),
		TEXT("float Radius = 17.5f;\n    UPROPERTY() FString Extra = TEXT(\"version two\");"));
	UClingTypedScriptFactory* Factory = NewObject<UClingTypedScriptFactory>();
	const UClingTypedScriptAsset* Asset = Cast<UClingTypedScriptAsset>(Factory->FactoryCreateNew(
		UClingTypedScriptAsset::StaticClass(), GetTransientPackage(), NAME_None, RF_Transient, nullptr, nullptr));
	TestTrue(TEXT("A new editor asset opens the single header without a nonexistent CPP tab"),
		Asset && Asset->HeaderPath == TEXT("Scripts/ScriptStructOnly.h") && Asset->ImplementationPaths.IsEmpty());
	State->Notification = ClingFileScripts::OnReflectionChanged().AddSP(State, &FClingStructOnlyState::OnRegistered);
	State->Deadline = FPlatformTime::Seconds() + 240.;
	AddCommand(new FFunctionLatentCommand([this, State] { return State->Poll(*this); }));
	return true;
}
#endif
