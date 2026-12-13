#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingNotebook.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/Paths.h"
#include "UObject/StrongObjectPtrTemplates.h"
#include "UObject/UObjectGlobals.h"

namespace
{
constexpr double StageTimeoutSeconds = 180.0;

struct FNotebookTestState
{
	TStrongObjectPtr<UClingNotebook> Notebook;
	FString ProjectionPath;
	FGuid FirstSessionId;
	FClingInterpreterScope FirstScope;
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

bool TestValue(FAutomationTestBase& Test, const UClingNotebook& Notebook, const TCHAR* Expression, int64 Expected)
{
	int64 Value = 0;
	FString Error;
	const bool bEvaluated = Notebook.GetInterpreter().EvaluateInteger(Expression, Value, Error);
	if (bEvaluated)
	{
		Test.AddInfo(FString::Printf(TEXT("%s returned %lld"), Expression, Value));
	}
	return Test.TestTrue(FString::Printf(TEXT("Evaluate %s %s"), Expression, *Error), bEvaluated) &&
		Test.TestEqual(Expression, Value, Expected);
}

bool TestSnapshot(FAutomationTestBase& Test, const UClingNotebook& Notebook, int64 Expected)
{
	return TestValue(Test, Notebook, TEXT("UEClingNotebookTestReadState()"), Expected);
}
}

IMPLEMENT_COMPLEX_AUTOMATION_TEST(FClingNotebookSequentialExecutionTest, "UECling.Notebook.SequentialExecution",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

void FClingNotebookSequentialExecutionTest::GetTests(TArray<FString>& OutNames, TArray<FString>& OutCommands) const
{
	OutNames = {TEXT("Embedded"), TEXT("ExternalWorker")};
	OutCommands = OutNames;
}

bool FClingNotebookSequentialExecutionTest::RunTest(const FString& Backend)
{
	const FString Name = TEXT("UEClingNotebookAutomation_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	if (!TestTrue(TEXT("Find the installed UECling plugin"), Plugin.IsValid()))
	{
		return false;
	}

	const TSharedRef<FNotebookTestState> State = MakeShared<FNotebookTestState>();
	State->Notebook.Reset(NewObject<UClingNotebook>(GetTransientPackage(), FName(*Name)));
	State->Notebook->SetInterpreterBackend(Backend == TEXT("ExternalWorker")
		? EClingInterpreterBackend::ExternalWorker : EClingInterpreterBackend::Embedded);
	State->ProjectionPath = FPaths::ConvertRelativePathToFull(
		Plugin->GetBaseDir() / TEXT("Source/ClingScript/Private/Notebook") / (Name + TEXT(".h")));
	State->AppendCell(TEXT("int UEClingNotebookTestState = 10;\n"
		"struct UEClingNotebookTestScope {};\n"
		"extern \"C\" int UEClingNotebookTestReadState() { return UEClingNotebookTestState; }\n"
		"extern \"C\" int UEClingNotebookTestBumpState(int Delta) { return UEClingNotebookTestState += Delta; }\n"));
	State->AppendCell(TEXT("int UEClingNotebookTestPrefix = (UEClingNotebookTestState += 2);\n"));
	State->Notebook->Cells[1].bExecuteInGameThread = true;
	State->Deadline = FPlatformTime::Seconds() + StageTimeoutSeconds;
	State->Notebook->RunCell(0);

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
		{
			if (!AreCellsSuccessful(*this, Notebook, 0) || !TestSnapshot(*this, Notebook, 10))
			{
				return Finish();
			}
			const FClingInterpreterSession Session = Notebook.GetInterpreter();
			State->FirstSessionId = Session.GetId();
			FString Error;
			State->FirstScope = Session.GetScope(TEXT("UEClingNotebookTestScope"), Error);
			if (!TestTrue(FString::Printf(TEXT("Get an opaque handle for the first cell's type %s"), *Error), State->FirstScope.IsValid()))
			{
				return Finish();
			}
			Notebook.RunCell(1);
			break;
		}

		case 1:
		{
			FString Error;
			const FClingInterpreterSession Session = Notebook.GetInterpreter();
			if (!AreCellsSuccessful(*this, Notebook, 1) || !TestSnapshot(*this, Notebook, 12) ||
				!TestEqual(TEXT("Independent Run commands used the same session"), Session.GetId(), State->FirstSessionId) ||
				!TestEqual(TEXT("Resolve the first cell's opaque scope after the second cell"),
					Session.GetName(State->FirstScope, Error), FString(TEXT("UEClingNotebookTestScope"))) ||
				!TestValue(*this, Notebook, TEXT("UEClingNotebookTestBumpState(7)"), 19))
			{
				return Finish();
			}
			State->AppendCell(TEXT("int UEClingNotebookTestAppend = (UEClingNotebookTestState += 3);\n"));
			Notebook.RunCell(2);
			break;
		}

		case 2:
			if (!AreCellsSuccessful(*this, Notebook, 2) || !TestSnapshot(*this, Notebook, 22))
			{
				return Finish();
			}
			Notebook.SetCellContent(1, TEXT("int UEClingNotebookTestPrefix = (UEClingNotebookTestState += 4);\n"));
			Notebook.RunToHere(2);
			break;

		case 3:
		{
			if (!AreCellsSuccessful(*this, Notebook, 2) || !TestSnapshot(*this, Notebook, 17))
			{
				return Finish();
			}
			const FClingInterpreterSession Session = Notebook.GetInterpreter();
			FString Error;
			TestTrue(TEXT("Replay uses a fresh session and rejects scope handles from the previous one"),
				Session.GetId() != State->FirstSessionId && Session.GetName(State->FirstScope, Error).IsEmpty() && !Error.IsEmpty());
			State->AppendCell(TEXT("#error UECLING_NOTEBOOK_TEST_INTENTIONAL_FAILURE\n"));
			State->AppendCell(TEXT("int UEClingNotebookTestTail = (UEClingNotebookTestState += 5);\n"));
			Notebook.RunToHere(4);
			break;
		}

		case 4:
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

		case 5:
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
