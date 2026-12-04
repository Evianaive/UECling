#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingFileScriptWorkspace.h"
#include "ClingScriptClassBrowser.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Templates/Function.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#include "Windows/WindowsHWrapper.h"

namespace
{
constexpr TCHAR ScriptPath[] = TEXT("/Script/UEClingScriptLiveCounter.ScriptLiveCounter");
constexpr TCHAR SeedBody[] = TEXT("return Value + Delta;");
constexpr TCHAR ChangedBody[] = TEXT("return Value + Delta + 20;");
constexpr TCHAR BrokenBody[] = TEXT("return MissingSymbol;");
constexpr int32 DeltaValue = 5;
constexpr int32 OverriddenValue = 11;

enum class EStep : uint8
{
	Initial,
	Edited,
	DefaultEdited,
	Failed,
	Restored
};

bool ReplaceFile(const FString& Path, TFunctionRef<bool(const TCHAR*)> Save)
{
	const FString Directory = FPaths::GetPath(Path);
	FString Temporary = FPaths::CreateTempFilename(*Directory, TEXT("UEClingSaveReload-"), TEXT(".tmp"));
	FString Destination = Path;
	FPaths::MakePlatformFilename(Temporary);
	FPaths::MakePlatformFilename(Destination);
	if (Save(*Temporary) && ::MoveFileExW(*Temporary, *Destination, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		return true;
	}
	IFileManager::Get().Delete(*Temporary, false, false, true);
	return false;
}

struct FSaveReloadTestState
{
	FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("Scripts/ScriptLiveCounter.cpp"));
	FString Header = FPaths::ChangeExtension(File, TEXT("h"));
	FString InitialText;
	TArray64<uint8> InitialBytes;
	FString LastWrittenText;
	FString InitialHeaderText;
	TArray64<uint8> InitialHeaderBytes;
	FString LastWrittenHeaderText;
	FString InitialGeneration;
	FString EditedGeneration;
	TStrongObjectPtr<UObject> Instance;
	TStrongObjectPtr<UObject> DefaultInstance;
	TStrongObjectPtr<UBlueprint> Blueprint;
	TStrongObjectPtr<UObject> BlueprintInstance;
	TStrongObjectPtr<UObject> DefaultBlueprintInstance;
	UBlueprintGeneratedClass* InitialBlueprintClass = nullptr;
	UFunction* InitialFunction = nullptr;
	EStep Step = EStep::Initial;
	double Deadline = 0.0;
	int32 DiagnosticLine = 1;
	bool bModified = false;
	bool bHeaderModified = false;

	bool ReadFixture(FAutomationTestBase& Test)
	{
		if (!Test.TestTrue(TEXT("Read the disposable script fixture"),
			FFileHelper::LoadFileToString(InitialText, *File) && FFileHelper::LoadFileToArray(InitialBytes, *File)
			&& FFileHelper::LoadFileToString(InitialHeaderText, *Header) && FFileHelper::LoadFileToArray(InitialHeaderBytes, *Header)))
		{
			return false;
		}
		const int32 Offset = InitialText.Find(SeedBody, ESearchCase::CaseSensitive);
		if (!Test.TestTrue(TEXT("The fixture has exactly one seed return"), Offset != INDEX_NONE
			&& InitialText.Find(SeedBody, ESearchCase::CaseSensitive, ESearchDir::FromStart,
				Offset + UE_ARRAY_COUNT(SeedBody) - 1) == INDEX_NONE))
		{
			return false;
		}
		for (int32 Index = 0; Index < Offset; ++Index)
		{
			DiagnosticLine += InitialText[Index] == TEXT('\n') ? 1 : 0;
		}
		Advance(EStep::Initial);
		return true;
	}

	bool CheckWorkspace(FAutomationTestBase& Test)
	{
		FString WorkspacePath;
		FString Error;
		if (!ClingFileScripts::PrepareWorkspace(WorkspacePath, Error))
		{
			Test.AddError(FString::Printf(TEXT("Prepare the file script workspace: %s"), *Error));
			return false;
		}
		FString Workspace;
		if (!Test.TestTrue(TEXT("PrepareWorkspace writes a .code-workspace file"), WorkspacePath.EndsWith(TEXT(".code-workspace"))
			&& FFileHelper::LoadFileToString(Workspace, *WorkspacePath)))
		{
			return false;
		}
		FString ScriptDirectory = FPaths::GetPath(File);
		FPaths::NormalizeDirectoryName(ScriptDirectory);
		Workspace.ReplaceInline(TEXT("\\\\"), TEXT("/"));
		const int32 FoldersStart = Workspace.Find(TEXT("\"folders\""));
		const int32 FoldersEnd = Workspace.Find(TEXT("]"), ESearchCase::CaseSensitive, ESearchDir::FromStart, FoldersStart);
		return Test.TestTrue(TEXT("The workspace folders include this project's Scripts directory"),
			FoldersStart != INDEX_NONE && FoldersEnd > FoldersStart
			&& Workspace.Mid(FoldersStart, FoldersEnd - FoldersStart)
				.Contains(FString::Printf(TEXT("\"%s\""), *ScriptDirectory)));
	}

	void Advance(EStep Next)
	{
		Step = Next;
		Deadline = FPlatformTime::Seconds() + 90.0;
	}

	bool SaveEdit(FAutomationTestBase& Test, const TCHAR* Body)
	{
		FString OnDisk;
		const FString& ExpectedText = bModified ? LastWrittenText : InitialText;
		if (!Test.TestTrue(TEXT("The fixture has not changed outside the test"),
			FFileHelper::LoadFileToString(OnDisk, *File) && OnDisk == ExpectedText))
		{
			return false;
		}
		const FString Edit = InitialText.Replace(SeedBody, Body, ESearchCase::CaseSensitive);
		if (!Test.TestTrue(TEXT("Save the script through the watched source path"), ReplaceFile(File, [&Edit](const TCHAR* Path)
		{
			return FFileHelper::SaveStringToFile(Edit, Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		})))
		{
			return false;
		}
		LastWrittenText = Edit;
		bModified = true;
		return true;
	}

	bool Restore(FAutomationTestBase& Test)
	{
		if (!bModified)
		{
			return true;
		}
		FString OnDisk;
		if (!Test.TestTrue(TEXT("Restore only the edit owned by the test"),
			FFileHelper::LoadFileToString(OnDisk, *File) && OnDisk == LastWrittenText))
		{
			return false;
		}
		bModified = !ReplaceFile(File, [this](const TCHAR* Path)
		{
			return FFileHelper::SaveArrayToFile(InitialBytes, Path);
		});
		return Test.TestFalse(TEXT("Restore the original script file bytes"), bModified);
	}

	bool SaveDefault(FAutomationTestBase& Test)
	{
		FString OnDisk;
		if (!Test.TestTrue(TEXT("The header has the original reflected default"), FFileHelper::LoadFileToString(OnDisk, *Header)
			&& OnDisk == InitialHeaderText && OnDisk.Contains(TEXT("int32 Value = 7;"))))
		{
			return false;
		}
		LastWrittenHeaderText = OnDisk.Replace(TEXT("int32 Value = 7;"), TEXT("int32 Value = 9;"), ESearchCase::CaseSensitive);
		bHeaderModified = ReplaceFile(Header, [this](const TCHAR* Path)
		{
			return FFileHelper::SaveStringToFile(LastWrittenHeaderText, Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		});
		return Test.TestTrue(TEXT("Save a default-only edit through the watched header path"), bHeaderModified);
	}

	bool RestoreHeader(FAutomationTestBase& Test)
	{
		if (!bHeaderModified)
		{
			return true;
		}
		FString OnDisk;
		if (!Test.TestTrue(TEXT("Restore only the header edit owned by the test"),
			FFileHelper::LoadFileToString(OnDisk, *Header) && OnDisk == LastWrittenHeaderText))
		{
			return false;
		}
		bHeaderModified = !ReplaceFile(Header, [this](const TCHAR* Path)
		{
			return FFileHelper::SaveArrayToFile(InitialHeaderBytes, Path);
		});
		return Test.TestFalse(TEXT("Restore the original header bytes"), bHeaderModified);
	}

	bool CheckReceiver(FAutomationTestBase& Test, UObject& Receiver, int32 ExpectedValue, int32 ExpectedResult)
	{
		UFunction* Function = Receiver.FindFunction(TEXT("Compute"));
		const FIntProperty* Value = FindFProperty<FIntProperty>(Receiver.GetClass(), TEXT("Value"));
		const FIntProperty* Delta = Function ? FindFProperty<FIntProperty>(Function, TEXT("Delta")) : nullptr;
		const FIntProperty* Result = Function ? CastField<FIntProperty>(Function->GetReturnProperty()) : nullptr;
		if (!Test.TestTrue(TEXT("The native function and reflected storage remain bound"),
			Function && Function == InitialFunction && Value && Delta && Result))
		{
			return false;
		}
		FStructOnScope Parameters(Function);
		Delta->SetPropertyValue_InContainer(Parameters.GetStructMemory(), DeltaValue);
		Receiver.ProcessEvent(Function, Parameters.GetStructMemory());
		const bool bValue = Test.TestEqual(FString::Printf(TEXT("%s reflected instance value"), *Receiver.GetClass()->GetName()),
			Value->GetPropertyValue_InContainer(&Receiver), ExpectedValue);
		return Test.TestEqual(FString::Printf(TEXT("%s ProcessEvent return"), *Receiver.GetClass()->GetName()),
			Result->GetPropertyValue_InContainer(Parameters.GetStructMemory()), ExpectedResult) && bValue;
	}

	bool CheckInstances(FAutomationTestBase& Test, int32 ExpectedValue, int32 ExpectedResult)
	{
		UClass* Class = FindObjectSafe<UClass>(nullptr, ScriptPath);
		if (!Test.TestTrue(TEXT("The native and Blueprint instances retain their exact types"),
			Class && Instance.IsValid() && Instance->GetClass() == Class && Blueprint.IsValid()
			&& Blueprint->GeneratedClass == InitialBlueprintClass && InitialBlueprintClass->GetSuperClass() == Class
			&& BlueprintInstance.IsValid() && BlueprintInstance->GetClass() == InitialBlueprintClass))
		{
			return false;
		}
		const bool bNative = CheckReceiver(Test, *Instance, ExpectedValue, ExpectedResult);
		return CheckReceiver(Test, *BlueprintInstance, ExpectedValue, ExpectedResult) && bNative;
	}

	bool PrepareInstance(FAutomationTestBase& Test, const ClingFileScripts::FStatus& Status)
	{
		UClass* Class = FindObjectSafe<UClass>(nullptr, ScriptPath);
		if (!Test.TestTrue(TEXT("The initial script generation registered the exact native class"),
			Class && Class->HasAnyClassFlags(CLASS_Native) && Status.ClassPath == ScriptPath))
		{
			return false;
		}
		FName BrowserPath;
		FString BrowserSource;
		int32 BrowserLine = 0;
		const int32 DeclarationOffset = InitialHeaderText.Find(TEXT("class UScriptLiveCounter"), ESearchCase::CaseSensitive);
		int32 DeclarationLine = 1;
		for (int32 Index = 0; Index < DeclarationOffset; ++Index)
		{
			DeclarationLine += InitialHeaderText[Index] == TEXT('\n') ? 1 : 0;
		}
		if (!Test.TestTrue(TEXT("The actual Content Browser lists the script class under project C++ Classes"),
			ClingScriptClassBrowser::FindClassItem(Status.ClassPath, BrowserPath, BrowserSource, BrowserLine)
			&& BrowserPath.ToString().Contains(TEXT("ScriptClasses")))
			|| !Test.TestTrue(TEXT("Class activation opens the authored declaration"), DeclarationOffset != INDEX_NONE
				&& FPaths::IsSamePath(Header, BrowserSource) && FPaths::FileExists(BrowserSource)
				&& BrowserLine == DeclarationLine))
		{
			return false;
		}
		Instance.Reset(NewObject<UObject>(GetTransientPackage(), Class));
		InitialFunction = Class->FindFunctionByName(TEXT("Compute"));
		if (!Test.TestTrue(TEXT("The active script class can parent an ordinary Blueprint"),
			FKismetEditorUtilities::CanCreateBlueprintOfClass(Class)))
		{
			return false;
		}
		UPackage* Package = GetTransientPackage();
		const FName Name = MakeUniqueObjectName(Package, UBlueprint::StaticClass(), TEXT("BP_ScriptLiveCounterSaveReload"));
		Blueprint.Reset(FKismetEditorUtilities::CreateBlueprint(Class, Package, Name, BPTYPE_Normal));
		if (!Test.TestTrue(TEXT("Create a transient Blueprint asset"), Blueprint.IsValid()))
		{
			return false;
		}
		Blueprint->SetFlags(RF_Transient);
		Blueprint->ClearFlags(RF_Standalone);
		FCompilerResultsLog Log;
		FKismetEditorUtilities::CompileBlueprint(Blueprint.Get(),
			EBlueprintCompileOptions::SkipSave | EBlueprintCompileOptions::SkipGarbageCollection, &Log);
		InitialBlueprintClass = Cast<UBlueprintGeneratedClass>(Blueprint->GeneratedClass);
		if (!Test.TestTrue(TEXT("Compile a normal Blueprint child of the native script class"),
			Log.NumErrors == 0 && Blueprint->IsUpToDate() && InitialBlueprintClass && InitialBlueprintClass->GetSuperClass() == Class))
		{
			return false;
		}
		BlueprintInstance.Reset(NewObject<UObject>(Package, InitialBlueprintClass));
		DefaultInstance.Reset(NewObject<UObject>(Package, Class));
		DefaultBlueprintInstance.Reset(NewObject<UObject>(Package, InitialBlueprintClass));
		const FIntProperty* Value = FindFProperty<FIntProperty>(Class, TEXT("Value"));
		if (!CheckInstances(Test, 7, 12) || !Value)
		{
			return false;
		}
		Value->SetPropertyValue_InContainer(Instance.Get(), OverriddenValue);
		Value->SetPropertyValue_InContainer(BlueprintInstance.Get(), OverriddenValue);
		return CheckInstances(Test, OverriddenValue, 16);
	}

	bool CheckDefaults(FAutomationTestBase& Test, int32 ExpectedDefault, int32 BodyBonus)
	{
		UClass* Class = Instance->GetClass();
		TStrongObjectPtr<UObject> NewNative(NewObject<UObject>(GetTransientPackage(), Class));
		TStrongObjectPtr<UObject> NewBlueprint(NewObject<UObject>(GetTransientPackage(), InitialBlueprintClass));
		const int32 ExpectedResult = ExpectedDefault + DeltaValue + BodyBonus;
		bool bPassed = true;
		for (UObject* Receiver : {Class->GetDefaultObject(), InitialBlueprintClass->GetDefaultObject(),
			DefaultInstance.Get(), DefaultBlueprintInstance.Get(), NewNative.Get(), NewBlueprint.Get()})
		{
			bPassed = CheckReceiver(Test, *Receiver, ExpectedDefault, ExpectedResult) && bPassed;
		}
		return CheckInstances(Test, OverriddenValue, OverriddenValue + DeltaValue + BodyBonus) && bPassed;
	}

	bool Finish(FAutomationTestBase& Test)
	{
		Restore(Test);
		RestoreHeader(Test);
		DefaultBlueprintInstance.Reset();
		DefaultInstance.Reset();
		BlueprintInstance.Reset();
		Blueprint.Reset();
		Instance.Reset();
		return true;
	}

	bool Poll(FAutomationTestBase& Test)
	{
		const ClingFileScripts::FStatus Status = ClingFileScripts::GetStatus();
		if (FPlatformTime::Seconds() >= Deadline)
		{
			Test.AddError(FString::Printf(TEXT("Timed out in file script step %d, phase %s, log %s, %s"),
				static_cast<int32>(Step), *Status.Phase, *Status.LogPath, *Status.Message));
			return Finish(Test);
		}
		if ((Step == EStep::Initial || Step == EStep::Edited || Step == EStep::DefaultEdited) && (Status.Phase == TEXT("build_failed")
			|| Status.Phase == TEXT("load_failed") || Status.Phase == TEXT("configuration_required")
			|| Status.Phase == TEXT("restart_required")))
		{
			Test.AddError(FString::Printf(TEXT("Unexpected file script phase %s, log %s, %s"),
				*Status.Phase, *Status.LogPath, *Status.Message));
			return Finish(Test);
		}
		switch (Step)
		{
		case EStep::Initial:
			if (Status.Phase != TEXT("active") || Status.ActiveGeneration.IsEmpty())
			{
				return false;
			}
			InitialGeneration = Status.ActiveGeneration;
			if (!PrepareInstance(Test, Status) || !SaveEdit(Test, ChangedBody))
			{
				return Finish(Test);
			}
			Advance(EStep::Edited);
			return false;

		case EStep::Edited:
			if (Status.Phase != TEXT("active") || Status.ActiveGeneration.IsEmpty() || Status.ActiveGeneration == InitialGeneration)
			{
				return false;
			}
			EditedGeneration = Status.ActiveGeneration;
			if (!CheckInstances(Test, OverriddenValue, 36) || !SaveDefault(Test))
			{
				return Finish(Test);
			}
			Advance(EStep::DefaultEdited);
			return false;

		case EStep::DefaultEdited:
			if (Status.Phase != TEXT("active") || Status.ActiveGeneration.IsEmpty() || Status.ActiveGeneration == EditedGeneration)
			{
				return false;
			}
			EditedGeneration = Status.ActiveGeneration;
			if (!CheckDefaults(Test, 9, 20) || !SaveEdit(Test, BrokenBody))
			{
				return Finish(Test);
			}
			Advance(EStep::Failed);
			return false;

		case EStep::Failed:
			if (Status.Phase != TEXT("build_failed"))
			{
				return false;
			}
			Test.TestEqual(TEXT("The failed build keeps the previous active generation"), Status.ActiveGeneration, EditedGeneration);
			Test.TestTrue(TEXT("The compiler diagnostic identifies the authored source file"),
				!Status.DiagnosticFile.IsEmpty() && FPaths::IsSamePath(Status.DiagnosticFile, File));
			Test.TestEqual(TEXT("The diagnostic identifies the failing return line"), Status.DiagnosticLine, DiagnosticLine);
			CheckDefaults(Test, 9, 20);
			if (!Restore(Test) || !RestoreHeader(Test))
			{
				Instance.Reset();
				return true;
			}
			Advance(EStep::Restored);
			return false;

		case EStep::Restored:
			if (Status.Phase != TEXT("active") || Status.ActiveGeneration.IsEmpty() || Status.ActiveGeneration == EditedGeneration)
			{
				return false;
			}
			CheckDefaults(Test, 7, 0);
			return Finish(Test);
		}
		return Finish(Test);
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingFileScriptSaveReloadTest, "UECling.FileScripts.SaveReload",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingFileScriptSaveReloadTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestFileScripts")))
	{
		AddInfo(TEXT("Run in the disposable ScriptLiveCounter project with -UEClingTestFileScripts."));
		return true;
	}
	const TSharedRef<FSaveReloadTestState> State = MakeShared<FSaveReloadTestState>();
	if (!State->ReadFixture(*this) || !State->CheckWorkspace(*this))
	{
		return false;
	}
	AddCommand(new FFunctionLatentCommand([this, State] { return State->Poll(*this); }));
	return true;
}

#endif
