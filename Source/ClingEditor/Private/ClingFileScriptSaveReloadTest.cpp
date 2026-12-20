#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingFileScriptWorkspace.h"
#include "ClingScriptClassBrowser.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/ObjectReferencer.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Templates/Function.h"
#include "UObject/ObjectKey.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#include "Windows/WindowsHWrapper.h"

namespace
{
constexpr TCHAR SeedBody[] = TEXT("return Value + Delta;");
constexpr TCHAR ChangedBody[] = TEXT("return Value + Delta + 20;");
constexpr TCHAR BrokenBody[] = TEXT("return MissingSymbol;");
constexpr int32 DeltaValue = 5;
constexpr int32 OverriddenValue = 11;
constexpr int32 AddedPropertyDefault = 23;

enum class EStep : uint8
{
	Initial,
	Edited,
	DefaultEdited,
	Failed,
	Restored,
	StructuralEdited,
	RemovalRejected,
	RemovalRetried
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
	const bool bManaged = !FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json"));
	const FString ScriptPath = bManaged ? FString::Printf(TEXT("/Script/%sScripts.ScriptLiveCounter"), FApp::GetProjectName())
		: FString(TEXT("/Script/UEClingScriptLiveCounter.ScriptLiveCounter"));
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
	TStrongObjectPtr<UObjectReferencer> ReloadReferences;
	TArray<FObjectKey> OldInstanceKeys;
	FObjectKey OldClassKey;
	FObjectKey OldSuperClassKey;
	FObjectKey OldFunctionKey;
	UBlueprintGeneratedClass* InitialBlueprintClass = nullptr;
	UFunction* ExpectedFunction = nullptr;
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
		return SaveHeaderEdit(Test,
			OnDisk.Replace(TEXT("int32 Value = 7;"), TEXT("int32 Value = 9;"), ESearchCase::CaseSensitive),
			TEXT("Save a default-only edit through the watched header path"));
	}

	bool SaveHeaderEdit(FAutomationTestBase& Test, FString Edit, const TCHAR* Description)
	{
		LastWrittenHeaderText = MoveTemp(Edit);
		bHeaderModified = ReplaceFile(Header, [this](const TCHAR* Path)
		{
			return FFileHelper::SaveStringToFile(LastWrittenHeaderText, Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		});
		return Test.TestTrue(Description, bHeaderModified);
	}

	bool SaveStructuralEdit(FAutomationTestBase& Test)
	{
		FString OnDisk;
		constexpr TCHAR ExistingField[] = TEXT("int32 Value = 7;");
		if (!Test.TestTrue(TEXT("The original header is still in place before adding a field"),
			FFileHelper::LoadFileToString(OnDisk, *Header) && OnDisk == InitialHeaderText
			&& OnDisk.Contains(ExistingField) && !OnDisk.Contains(TEXT("ReloadBonus"))))
		{
			return false;
		}

		UClass* ReferencerClass = FindObjectSafe<UClass>(nullptr, TEXT("/Script/Engine.ObjectReferencer"));
		if (!Test.TestNotNull(TEXT("Find the stock reflected object reference holder"), ReferencerClass))
		{
			return false;
		}
		ReloadReferences.Reset(static_cast<UObjectReferencer*>(NewObject<UObject>(GetTransientPackage(), ReferencerClass)));
		OldClassKey = FObjectKey(Instance->GetClass());
		OldSuperClassKey = FObjectKey(Instance->GetClass()->GetSuperClass());
		OldFunctionKey = FObjectKey(ExpectedFunction);
		for (UObject* Object : {Instance.Get(), BlueprintInstance.Get(), DefaultInstance.Get(), DefaultBlueprintInstance.Get()})
		{
			ReloadReferences->ReferencedObjects.Add(Object);
			OldInstanceKeys.Emplace(Object);
		}
		Instance.Reset();
		BlueprintInstance.Reset();
		DefaultInstance.Reset();
		DefaultBlueprintInstance.Reset();
		InitialBlueprintClass = nullptr;
		ExpectedFunction = nullptr;

		const int32 FieldEnd = OnDisk.Find(ExistingField, ESearchCase::CaseSensitive) + UE_ARRAY_COUNT(ExistingField) - 1;
		OnDisk.InsertAt(FieldEnd, FString::Printf(TEXT("\n\n    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = \"Counter\")\n"
			"    int32 ReloadBonus = %d;"), AddedPropertyDefault));
		return SaveHeaderEdit(Test, MoveTemp(OnDisk), TEXT("Save an added reflected field through the watched header path"));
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
			Function && Function == ExpectedFunction && Value && Delta && Result))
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
		UClass* Class = FindObjectSafe<UClass>(nullptr, *ScriptPath);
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
		UClass* Class = FindObjectSafe<UClass>(nullptr, *ScriptPath);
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
		ExpectedFunction = Class->FindFunctionByName(TEXT("Compute"));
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

	bool CheckStructuralEdit(FAutomationTestBase& Test)
	{
		UClass* Class = FindObjectSafe<UClass>(nullptr, *ScriptPath);
		if (!Test.TestTrue(TEXT("The script path names a replacement native class with the same parent"),
			Class && Class->HasAnyClassFlags(CLASS_Native) && FObjectKey(Class) != OldClassKey
			&& FObjectKey(Class->GetSuperClass()) == OldSuperClassKey))
		{
			return false;
		}
		UClass* BlueprintClass = Blueprint->GeneratedClass.Get();
		ExpectedFunction = Class->FindFunctionByName(TEXT("Compute"));
		const FIntProperty* Added = FindFProperty<FIntProperty>(Class, TEXT("ReloadBonus"));
		if (!Test.TestTrue(TEXT("The Blueprint child and replacement reflection bind to the new class"),
			BlueprintClass && Blueprint->ParentClass == Class && BlueprintClass->GetSuperClass() == Class
			&& ExpectedFunction && FObjectKey(ExpectedFunction) != OldFunctionKey && Added))
		{
			return false;
		}

		const TArray<TObjectPtr<UObject>>& Objects = ReloadReferences->ReferencedObjects;
		const UClass* ExpectedClasses[] = {Class, BlueprintClass, Class, BlueprintClass};
		const int32 ExpectedValues[] = {OverriddenValue, OverriddenValue, 7, 7};
		if (!Test.TestEqual(TEXT("The reflected holder keeps all four references"), Objects.Num(),
			static_cast<int32>(UE_ARRAY_COUNT(ExpectedClasses))))
		{
			return false;
		}
		bool bPassed = true;
		for (int32 Index = 0; Index < Objects.Num(); ++Index)
		{
			UObject* Object = Objects[Index].Get();
			if (!Test.TestTrue(FString::Printf(TEXT("The reflected holder redirects instance %d to the expected class"), Index),
				IsValid(Object) && Object->GetClass() == ExpectedClasses[Index] && FObjectKey(Object) != OldInstanceKeys[Index]))
			{
				return false;
			}
			const int32 Value = ExpectedValues[Index];
			bPassed = CheckReceiver(Test, *Object, Value, Value + DeltaValue) && bPassed;
			bPassed = Test.TestEqual(TEXT("The migrated object gets the added field default"),
				Added->GetPropertyValue_InContainer(Object), AddedPropertyDefault) && bPassed;
		}
		TStrongObjectPtr<UObject> NewNative(NewObject<UObject>(GetTransientPackage(), Class));
		TStrongObjectPtr<UObject> NewBlueprint(NewObject<UObject>(GetTransientPackage(), BlueprintClass));
		for (UObject* Object : {Class->GetDefaultObject(), BlueprintClass->GetDefaultObject(), NewNative.Get(), NewBlueprint.Get()})
		{
			bPassed = Test.TestEqual(TEXT("The replacement default object or new instance has the added field default"),
				Added->GetPropertyValue_InContainer(Object), AddedPropertyDefault) && bPassed;
		}
		Added->SetPropertyValue_InContainer(Objects[0].Get(), AddedPropertyDefault + 1);
		bPassed = Test.TestEqual(TEXT("The added field can be written on a migrated instance"),
			Added->GetPropertyValue_InContainer(Objects[0].Get()), AddedPropertyDefault + 1) && bPassed;
		return CheckReceiver(Test, *Objects[0], OverriddenValue, OverriddenValue + DeltaValue) && bPassed;
	}

	bool Finish(FAutomationTestBase& Test)
	{
		Restore(Test);
		RestoreHeader(Test);
		ReloadReferences.Reset();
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
		if ((Step == EStep::Initial || Step == EStep::Edited || Step == EStep::DefaultEdited || Step == EStep::StructuralEdited)
			&& (Status.Phase == TEXT("build_failed")
			|| Status.Phase == TEXT("load_failed") || Status.Phase == TEXT("configuration_required")
			|| Status.Phase == TEXT("restart_required") || Status.Phase == TEXT("migration_required")))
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
			EditedGeneration = Status.ActiveGeneration;
			if (!CheckDefaults(Test, 7, 0) || !SaveStructuralEdit(Test))
			{
				return Finish(Test);
			}
			Advance(EStep::StructuralEdited);
			return false;

		case EStep::StructuralEdited:
			if (Status.Phase != TEXT("active") || Status.ActiveGeneration.IsEmpty() || Status.ActiveGeneration == EditedGeneration)
			{
				return false;
			}
			if (!CheckStructuralEdit(Test) || !RestoreHeader(Test))
			{
				return Finish(Test);
			}
			EditedGeneration = Status.ActiveGeneration;
			Advance(EStep::RemovalRejected);
			return false;

		case EStep::RemovalRejected:
			if (Status.Phase == TEXT("active") && Status.ActiveGeneration != EditedGeneration)
			{
				Test.AddError(TEXT("Removing a reflected field unexpectedly installed another generation"));
				return Finish(Test);
			}
			if (Status.Phase != TEXT("migration_required"))
			{
				return false;
			}
			Test.TestEqual(TEXT("Removing a field retains the last active generation"), Status.ActiveGeneration, EditedGeneration);
			if (bManaged)
			{
				const auto& Types = ClingFileScripts::GetLatestReflection();
				Test.TestEqual(TEXT("Rejected migration still registered the compiled types"), Types.Generation, Status.CandidateGeneration);
				Test.TestFalse(TEXT("A separate package protects old instances"), Types.SessionPackage.IsEmpty());
				UClass* PendingClass = ClingFileScripts::FindLatestClass(ScriptPath);
				if (Test.TestNotNull(TEXT("The session class can be resolved by its declared path"), PendingClass))
				{
					Test.TestTrue(TEXT("The session class is separate and transient"),
						PendingClass->HasAnyFlags(RF_Transient) && PendingClass != FindObjectSafe<UClass>(nullptr, *ScriptPath));
					Test.TestNull(TEXT("The session class has the edited layout"), PendingClass->FindPropertyByName(TEXT("ReloadBonus")));
				}
			}
			if (UObject* Object = ReloadReferences->ReferencedObjects[0].Get(); IsValid(Object))
			{
				const FIntProperty* Added = FindFProperty<FIntProperty>(Object->GetClass(), TEXT("ReloadBonus"));
				Test.TestTrue(TEXT("The rejected candidate leaves the migrated object's field and value intact"),
					Added && Added->GetPropertyValue_InContainer(Object) == AddedPropertyDefault + 1);
				CheckReceiver(Test, *Object, OverriddenValue, OverriddenValue + DeltaValue);
				if (bManaged && Added)
				{
					Added->SetPropertyValue_InContainer(Object, AddedPropertyDefault);
					ClingFileScripts::RequestBuild();
					Advance(EStep::RemovalRetried);
					return false;
				}
			}
			else
			{
				Test.AddError(TEXT("The rejected candidate invalidated a migrated object"));
			}
			return Finish(Test);

		case EStep::RemovalRetried:
			if (Status.Phase != TEXT("active") || Status.ActiveGeneration.IsEmpty() || Status.ActiveGeneration == EditedGeneration)
			{
				return false;
			}
			if (UClass* Class = FindObjectSafe<UClass>(nullptr, *ScriptPath))
			{
				Test.TestNull(TEXT("Reset and retry removes the field in the same Editor"), Class->FindPropertyByName(TEXT("ReloadBonus")));
				Test.TestTrue(TEXT("Resolution returned to the canonical class after retry"),
					ClingFileScripts::GetLatestReflection().SessionPackage.IsEmpty() &&
					ClingFileScripts::FindLatestClass(ScriptPath) == Class);
				ExpectedFunction = Class->FindFunctionByName(TEXT("Compute"));
				const auto& Objects = ReloadReferences->ReferencedObjects;
				for (int32 Index = 0; Index < Objects.Num(); ++Index)
				{
					if (Test.TestTrue(TEXT("Reset and retry keeps a reflected reference"), IsValid(Objects[Index].Get()) && Objects[Index]->IsA(Class)))
					{
						const int32 Value = Index < 2 ? OverriddenValue : 7;
						CheckReceiver(Test, *Objects[Index], Value, Value + DeltaValue);
					}
				}
			}
			else
			{
				Test.AddError(TEXT("Missing script class after retry"));
			}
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
