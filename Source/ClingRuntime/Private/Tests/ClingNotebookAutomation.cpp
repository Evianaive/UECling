#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingNotebook.h"
#include "ClingRuntime.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "UObject/StrongObjectPtrTemplates.h"
#include "UObject/UObjectGlobals.h"

namespace
{
constexpr double StageTimeoutSeconds = 180.0;

struct FNotebookTestState
{
	TStrongObjectPtr<UClingNotebook> Notebook;
	FString ProjectionPath;
	double Deadline = 0.0;
	int32 Stage = 0;

	void AppendCell(const TCHAR* Source) const
	{
		Notebook->AddNewCell();
		Notebook->SetCellContent(Notebook->Cells.Num() - 1, Source);
	}
};

bool AreCellsSuccessful(FAutomationTestBase& Test, const UClingNotebook& Notebook, int32 LastIndex)
{
	bool bSuccessful = true;
	for (int32 Index = 0; Index <= LastIndex; ++Index)
	{
		const FClingNotebookCellData& Cell = Notebook.Cells[Index];
		bSuccessful &= Test.TestTrue(FString::Printf(TEXT("Cell %d completed with output: %s"), Index, *Cell.Output),
			Cell.CompilationState == EClingCellCompilationState::Completed &&
			Cell.LastCompilationResult.bSuccess && Cell.bHasOutput && !Cell.Output.IsEmpty());
	}
	return bSuccessful;
}

bool TestSnapshot(FAutomationTestBase& Test, UClingNotebook& Notebook, int32 Expected)
{
	CppImpl::CppInterpWrapper& Interpreter = Notebook.GetInterpreter();
	FScopeLock Lock(&FClingRuntimeModule::Get().GetCppInterOpLock());
	const auto ReadState = reinterpret_cast<int (*)()>(Interpreter.GetFunctionAddress("UEClingNotebookTestReadState"));
	return Test.TestTrue(TEXT("The live Notebook JIT exposes the state reader"), ReadState != nullptr) &&
		Test.TestEqual(TEXT("The Notebook's live native state"), ReadState(), Expected);
}

bool BumpStateBetweenRuns(FAutomationTestBase& Test, UClingNotebook& Notebook)
{
	CppImpl::CppInterpWrapper& Interpreter = Notebook.GetInterpreter();
	FScopeLock Lock(&FClingRuntimeModule::Get().GetCppInterOpLock());
	const auto BumpState = reinterpret_cast<int (*)(int)>(Interpreter.GetFunctionAddress("UEClingNotebookTestBumpState"));
	return Test.TestTrue(TEXT("The live Notebook JIT exposes the native mutator"), BumpState != nullptr) &&
		Test.TestEqual(TEXT("Native mutation between separate Run commands"), BumpState(7), 19);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNotebookSequentialExecutionTest, "UECling.Notebook.SequentialExecution",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNotebookSequentialExecutionTest::RunTest(const FString&)
{
	const FString Name = TEXT("UEClingNotebookAutomation_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	if (!TestTrue(TEXT("Find the installed UECling plugin"), Plugin.IsValid()))
	{
		return false;
	}

	const TSharedRef<FNotebookTestState> State = MakeShared<FNotebookTestState>();
	State->Notebook.Reset(NewObject<UClingNotebook>(GetTransientPackage(), FName(*Name)));
	State->ProjectionPath = FPaths::ConvertRelativePathToFull(
		Plugin->GetBaseDir() / TEXT("Source/ClingScript/Private/Notebook") / (Name + TEXT(".h")));
	State->AppendCell(TEXT("int UEClingNotebookTestState = 10;\n"
		"extern \"C\" int UEClingNotebookTestReadState() { return UEClingNotebookTestState; }\n"
		"extern \"C\" int UEClingNotebookTestBumpState(int Delta) { return UEClingNotebookTestState += Delta; }\n"));
	State->AppendCell(TEXT("int UEClingNotebookTestPrefix = (UEClingNotebookTestState += 2);\n"));
	State->Deadline = FPlatformTime::Seconds() + StageTimeoutSeconds;
	State->Notebook->RunToHere(1);

	AddCommand(new FFunctionLatentCommand([this, State]()
	{
		UClingNotebook& Notebook = *State->Notebook.Get();
		if (Notebook.bIsCompiling || Notebook.bIsProcessingQueue || Notebook.bIsInitializingInterpreter)
		{
			if (FPlatformTime::Seconds() < State->Deadline)
			{
				return false;
			}
			AddError(FString::Printf(TEXT("Timed out waiting for Notebook stage %d"), State->Stage));
			return true;
		}

		const auto Finish = [&Notebook, this, &State]()
		{
			Notebook.RestartInterpreter();
			if (FPaths::FileExists(State->ProjectionPath))
			{
				TestTrue(TEXT("Remove the temporary Notebook source projection"),
					IFileManager::Get().Delete(*State->ProjectionPath));
			}
			return true;
		};
		if (!TestTrue(TEXT("Notebook has drained the public execution queue"),
			Notebook.ExecutionQueue.IsEmpty() && Notebook.CompilingCells.IsEmpty()))
		{
			return Finish();
		}

		State->Deadline = FPlatformTime::Seconds() + StageTimeoutSeconds;
		switch (State->Stage++)
		{
		case 0:
			if (!AreCellsSuccessful(*this, Notebook, 1) || !TestSnapshot(*this, Notebook, 12) ||
				!BumpStateBetweenRuns(*this, Notebook))
			{
				return Finish();
			}
			State->AppendCell(TEXT("int UEClingNotebookTestAppend = (UEClingNotebookTestState += 3);\n"));
			Notebook.RunCell(2);
			break;

		case 1:
			if (!AreCellsSuccessful(*this, Notebook, 2) || !TestSnapshot(*this, Notebook, 22))
			{
				return Finish();
			}
			Notebook.SetCellContent(1, TEXT("int UEClingNotebookTestPrefix = (UEClingNotebookTestState += 4);\n"));
			Notebook.RunToHere(2);
			break;

		case 2:
			if (!AreCellsSuccessful(*this, Notebook, 2) || !TestSnapshot(*this, Notebook, 17))
			{
				return Finish();
			}
			State->AppendCell(TEXT("#error UECLING_NOTEBOOK_TEST_INTENTIONAL_FAILURE\n"));
			State->AppendCell(TEXT("int UEClingNotebookTestTail = (UEClingNotebookTestState += 5);\n"));
			Notebook.RunToHere(4);
			break;

		case 3:
		{
			const FClingNotebookCellData& Failed = Notebook.Cells[3];
			const FClingNotebookCellData& Skipped = Notebook.Cells[4];
			const bool bFailureReported = TestTrue(TEXT("The failing cell exposes the intentional Clang error"),
				!Failed.LastCompilationResult.bSuccess && Failed.bHasOutput &&
				Failed.LastCompilationResult.ErrorOutput.Contains(TEXT("UECLING_NOTEBOOK_TEST_INTENTIONAL_FAILURE")) &&
				Failed.Output == Failed.LastCompilationResult.ErrorOutput);
			const bool bStopped = TestTrue(TEXT("The failed cell stops the remaining queued cells"),
				Skipped.CompilationState == EClingCellCompilationState::Idle &&
				!Skipped.LastCompilationResult.bSuccess && !Skipped.bHasOutput && Skipped.Output.IsEmpty());
			if (!bFailureReported || !bStopped)
			{
				return Finish();
			}
			Notebook.SetCellContent(3, TEXT("int UEClingNotebookTestRepaired = (UEClingNotebookTestState += 1);\n"));
			Notebook.RunToHere(4);
			break;
		}

		case 4:
			if (AreCellsSuccessful(*this, Notebook, 4))
			{
				TestSnapshot(*this, Notebook, 23);
			}
			return Finish();

		default:
			return Finish();
		}
		return false;
	}));
	return true;
}

#endif
