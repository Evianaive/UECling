#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingFileScriptWorkspace.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"

namespace ClingReflectionTests
{
struct FNativeProbe
{
	FString Path = FPaths::ProjectDir() / TEXT("Scripts/ScriptRich.cpp");
	FString Previous, Edited;
	TArray<uint8> Saved;
	TStrongObjectPtr<UObject> Receiver;
	TStrongObjectPtr<UObject> Board;
	int32 NextExpected = 42;
	double Deadline = FPlatformTime::Seconds() + 360;

	bool Finish(FAutomationTestBase& Test)
	{
		FString Disk;
		if (!Saved.IsEmpty() && FFileHelper::LoadFileToString(Disk, *Path) && Disk.Equals(Edited, ESearchCase::CaseSensitive))
		{
			Test.TestTrue(TEXT("Restore the fixture"), FFileHelper::SaveArrayToFile(Saved, *Path));
		}
		return true;
	}

	bool Call(FAutomationTestBase& Test, int32 Expected)
	{
		UFunction* Fn = Receiver->FindFunction(TEXT("Describe"));
		if (!Fn) return false;
		auto* Prefix = FindFProperty<FStrProperty>(Fn, TEXT("Prefix"));
		auto* Amount = FindFProperty<FIntProperty>(Fn, TEXT("Amount"));
		auto* Double = FindFProperty<FBoolProperty>(Fn, TEXT("bDouble"));
		auto* Output = FindFProperty<FIntProperty>(Fn, TEXT("OutValue"));
		auto* Result = CastField<FStrProperty>(Fn->GetReturnProperty());
		if (!Prefix || !Amount || !Double || !Output || !Result || !Output->HasAllPropertyFlags(CPF_OutParm))
		{
			return false;
		}
		FStructOnScope Frame(Fn);
		uint8* Data = Frame.GetStructMemory();
		Prefix->SetPropertyValue_InContainer(Data, TEXT("test-"));
		Amount->SetPropertyValue_InContainer(Data, 4);
		Double->SetPropertyValue_InContainer(Data, true);
		Receiver->ProcessEvent(Fn, Data);
		const FString Value = Result->GetPropertyValue_InContainer(Data);
		Test.AddInfo(FString::Printf(TEXT("Describe returned %s, out %d"), *Value, Output->GetPropertyValue_InContainer(Data)));
		return Value == FString::Printf(TEXT("test-demo%d"), Expected) && Output->GetPropertyValue_InContainer(Data) == Expected;
	}

	bool CheckTypes(FAutomationTestBase& Test, UClass* Class)
	{
		auto* Scores = FindFProperty<FArrayProperty>(Class, TEXT("Scores"));
		auto* Score = Scores ? CastField<FStructProperty>(Scores->Inner) : nullptr;
		auto* Phase = FindFProperty<FEnumProperty>(Class, TEXT("Phase"));
		if (!Score || !Phase || !FindFProperty<FBoolProperty>(Class, TEXT("bEnabled")) ||
			!FindFProperty<FNameProperty>(Class, TEXT("Tag")) || !FindFProperty<FTextProperty>(Class, TEXT("Caption")) ||
			!FindFProperty<FStrProperty>(Class, TEXT("Title")) || !FindFProperty<FDoubleProperty>(Class, TEXT("Weight")) ||
			!FindFProperty<FStructProperty>(Class, TEXT("Location")) || !FindFProperty<FSetProperty>(Class, TEXT("Keys")) ||
			!FindFProperty<FMapProperty>(Class, TEXT("Counts")) || !FindFProperty<FSoftObjectProperty>(Class, TEXT("Soft")) ||
			!FindFProperty<FClassProperty>(Class, TEXT("Kind")) || !FindFProperty<FMulticastDelegateProperty>(Class, TEXT("Changed")))
		{
			return false;
		}

		UFunction* Assign = Receiver->FindFunction(TEXT("Assign"));
		UFunction* Make = Receiver->FindFunction(TEXT("MakeScore"));
		UFunction* Event = Receiver->FindFunction(TEXT("Notify"));
		UFunction* Enabled = Receiver->FindFunction(TEXT("Enabled"));
		if (!Assign || !Make || !Enabled || !Event || !Event->HasAllFunctionFlags(FUNC_Event)
			|| !Enabled->HasAllFunctionFlags(FUNC_Event | FUNC_Native) || !Make->HasAllFunctionFlags(FUNC_Static)) return false;
		auto* Target = FindFProperty<FObjectProperty>(Class, TEXT("Target"));
		auto* Total = FindFProperty<FInt64Property>(Class, TEXT("Total"));
		auto* Object = FindFProperty<FObjectProperty>(Assign, TEXT("Object"));
		auto* Values = FindFProperty<FArrayProperty>(Assign, TEXT("Values"));
		if (!Target || !Total || !Object || !Values || !CastField<FIntProperty>(Values->Inner)) return false;
		FStructOnScope Args(Assign);
		Object->SetObjectPropertyValue_InContainer(Args.GetStructMemory(), Receiver.Get());
		*Values->ContainerPtrToValuePtr<TArray<int32>>(Args.GetStructMemory()) = {4, 5, 6};
		Receiver->ProcessEvent(Assign, Args.GetStructMemory());
		if (Target->GetObjectPropertyValue_InContainer(Receiver.Get()) != Receiver.Get()
			|| Total->GetPropertyValue_InContainer(Receiver.Get()) != 15) return false;

		auto* Name = FindFProperty<FNameProperty>(Make, TEXT("Name"));
		auto* Count = FindFProperty<FIntProperty>(Make, TEXT("Count"));
		auto* Return = CastField<FStructProperty>(Make->GetReturnProperty());
		if (!Name || !Count || !Return || Return->Struct != Score->Struct) return false;
		auto* Label = FindFProperty<FStrProperty>(Score->Struct, TEXT("Label"));
		auto* Number = FindFProperty<FIntProperty>(Score->Struct, TEXT("Count"));
		if (!Label || !Number) return false;
		FStructOnScope Input(Make);
		Name->SetPropertyValue_InContainer(Input.GetStructMemory(), FName(TEXT("DemoScore")));
		Count->SetPropertyValue_InContainer(Input.GetStructMemory(), 123);
		Class->GetDefaultObject()->ProcessEvent(Make, Input.GetStructMemory());
		uint8* Out = Return->ContainerPtrToValuePtr<uint8>(Input.GetStructMemory());
		Test.AddInfo(TEXT("Checked properties, events, multicast delegate, UObject, array and static struct return"));
		return Label->GetPropertyValue_InContainer(Out) == TEXT("DemoScore") && Number->GetPropertyValue_InContainer(Out) == 123;
	}

	bool CheckBoard(FAutomationTestBase& Test, UClass* Base, int32 Expected)
	{
		if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestMultipleHeaders"))) return true;
		const FString Name = TEXT("/Script/") + FString(FApp::GetProjectName()) + TEXT("Scripts.ScriptBoard");
		UClass* Class = FindObjectSafe<UClass>(nullptr, *Name);
		if (!Class || Class->GetSuperClass() != Base) return false;
		const auto Status = ClingFileScripts::GetStatus();
		if (!Status.Classes.ContainsByPredicate([&](const auto& Entry)
			{ return Entry.ClassPath == Name && Entry.SourceFile.EndsWith(TEXT("ScriptBoard.h")) && Entry.SourceLine > 0; }))
			return false;
		if (!Board.IsValid()) Board.Reset(NewObject<UObject>(GetTransientPackage(), Class));
		auto* Widget = FindFProperty<FObjectPropertyBase>(Class, TEXT("Widget"));
		auto* Display = FindFProperty<FStructProperty>(Class, TEXT("Display"));
		auto* Fn = Board->FindFunction(TEXT("RefreshScore"));
		if (!Widget || !Widget->PropertyClass || Widget->PropertyClass->GetPathName() != TEXT("/Script/UMG.UserWidget")
			|| !Display || !Display->Struct || !Fn || Board->GetClass() != Class) return false;
		auto* Value = CastField<FIntProperty>(Fn->GetReturnProperty());
		auto* Count = FindFProperty<FIntProperty>(Display->Struct, TEXT("Count"));
		auto* Label = FindFProperty<FStrProperty>(Display->Struct, TEXT("Label"));
		if (!Value || !Count || !Label) return false;
		FStructOnScope Args(Fn);
		Board->ProcessEvent(Fn, Args.GetStructMemory());
		uint8* Data = Display->ContainerPtrToValuePtr<uint8>(Board.Get());
		Test.AddInfo(FString::Printf(TEXT("ScriptBoard calls ScriptRich, result %d"), Value->GetPropertyValue_InContainer(Args.GetStructMemory())));
		return Value->GetPropertyValue_InContainer(Args.GetStructMemory()) == Expected &&
			Count->GetPropertyValue_InContainer(Data) == Expected &&
			Label->GetPropertyValue_InContainer(Data) == TEXT("board-demo") + FString::FromInt(Expected);
	}

	bool Poll(FAutomationTestBase& Test)
	{
		const auto Status = ClingFileScripts::GetStatus();
		if (FPlatformTime::Seconds() > Deadline || Status.Phase.EndsWith(TEXT("failed")) ||
			Status.Phase == TEXT("restart_required") || Status.Phase == TEXT("configuration_required"))
		{
			Test.AddError(Status.Phase + TEXT(" ") + Status.Message);
			return Finish(Test);
		}
		if (Status.Phase != TEXT("active") || Status.ActiveGeneration == Previous) return false;
		const FString Name = TEXT("/Script/") + FString(FApp::GetProjectName()) + TEXT("Scripts.ScriptRich");
		UClass* Class = FindObjectSafe<UClass>(nullptr, *Name);
		if (!Test.TestNotNull(TEXT("ScriptRich registered"), Class)) return Finish(Test);
		if (!Receiver.IsValid())
		{
			if (FParse::Param(FCommandLine::Get(), TEXT("UEClingTestUmgField")))
			{
				auto* UI = FindFProperty<FObjectPropertyBase>(Class, TEXT("UI"));
				if (!Test.TestTrue(TEXT("UMG reflected reference"), UI && UI->PropertyClass &&
					UI->PropertyClass->GetPathName() == TEXT("/Script/UMG.UserWidget"))) return Finish(Test);
				Test.AddInfo(TEXT("The UI property's class is /Script/UMG.UserWidget."));
			}
			if (Status.bUpToDate)
			{
				Test.TestTrue(TEXT("A no-op build never produces a new PCM"), !Status.NewPcms);
				Test.AddInfo(TEXT("Unchanged input. The cached DLL was reused without invoking the compiler."));
			}
			else if (FParse::Param(FCommandLine::Get(), TEXT("UEClingTestWarmNativeModules")))
			{
				Test.TestTrue(TEXT("A reflected script edit keeps native PCMs"), Status.CachedPcms > 0 && !Status.NewPcms);
			}
			Receiver.Reset(NewObject<UObject>(GetTransientPackage(), Class));
			FString Source;
			if (!Test.TestTrue(TEXT("UHT types and functions"), CheckTypes(Test, Class)) ||
				!Test.TestTrue(TEXT("First call"), Call(Test, 15)) ||
				!Test.TestTrue(TEXT("Cross-header subclass call"), CheckBoard(Test, Class, 15)) ||
				!FFileHelper::LoadFileToString(Source, *Path) || !FFileHelper::LoadFileToArray(Saved, *Path))
			{
				return Finish(Test);
			}
			Edited = Source.Replace(TEXT("(bDouble ? 2 : 1) + 7;"), TEXT("(bDouble ? 2 : 1) + 34;"));
			if (!Test.TestTrue(TEXT("Edit disposable example only"), Edited != Source &&
				FFileHelper::SaveStringToFile(Edited, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))) return Finish(Test);
			Previous = Status.ActiveGeneration;
			ClingFileScripts::RequestBuild();
			return false;
		}
		Test.TestTrue(TEXT("Same object and class"), Receiver->GetClass() == Class);
		Test.TestTrue(TEXT("Updated call through the same object"), Call(Test, NextExpected));
		Test.TestTrue(TEXT("Updated cross-header call through the same subclass"), CheckBoard(Test, Class, NextExpected));
		Test.TestTrue(TEXT("Reused registration types"), CheckTypes(Test, Class));
		Test.TestTrue(TEXT("Reused UE PCMs"), Status.CachedPcms > 0 && !Status.NewPcms);
		if (NextExpected < 45 && FParse::Param(FCommandLine::Get(), TEXT("UEClingTestRepeatedEdits")))
		{
			FString Current;
			const FString Next = Edited.Replace(*FString::Printf(TEXT("(bDouble ? 2 : 1) + %d;"), NextExpected - 8),
				*FString::Printf(TEXT("(bDouble ? 2 : 1) + %d;"), NextExpected - 7));
			if (!Test.TestTrue(TEXT("Replace only our own previous edit"), Next != Edited &&
				FFileHelper::LoadFileToString(Current, *Path) && Current.Equals(Edited, ESearchCase::CaseSensitive) &&
				FFileHelper::SaveStringToFile(Next, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))) return Finish(Test);
			Edited = Next;
			++NextExpected;
			Previous = Status.ActiveGeneration;
			ClingFileScripts::RequestBuild();
			return false;
		}
		return Finish(Test);
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativeReflection, "UECling.TypedScriptAssets.NativeReflection",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativeReflection::RunTest(const FString&)
{
	if (FParse::Param(FCommandLine::Get(), TEXT("UEClingTestNativeReflection")))
	{
		auto Probe = MakeShared<ClingReflectionTests::FNativeProbe>();
		AddCommand(new FFunctionLatentCommand([this, Probe]() { return Probe->Poll(*this); }));
	}
	return true;
}
#endif
