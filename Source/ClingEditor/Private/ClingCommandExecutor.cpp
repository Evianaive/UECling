
#include "ClingCommandExecutor.h"
#include "ClingRuntime.h"
#include "Toolkits/GlobalEditorCommonCommands.h"

#define LOCTEXT_NAMESPACE "ClingCommandExecutor"

FName FClingCommandExecutor::StaticName()
{
	static const FName CmdExecName = TEXT("Cling");
	return CmdExecName;
}

FName FClingCommandExecutor::GetName() const
{
	return StaticName();
}

FText FClingCommandExecutor::GetDisplayName() const
{
	return LOCTEXT("ClingCommandExecutorDisplayName", "Cling");
}

FText FClingCommandExecutor::GetDescription() const
{
	return LOCTEXT("ClingCommandExecutorDescription", "Execute Cpp scripts");
}

FText FClingCommandExecutor::GetHintText() const
{
	return LOCTEXT("ClingCommandExecutorHintText", "Enter Cpp Script");
}

#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
void FClingCommandExecutor::GetAutoCompleteSuggestions(const TCHAR* Input, TArray<FString>& Out)
{
}
#endif

void FClingCommandExecutor::GetExecHistory(TArray<FString>& Out)
{
	IConsoleManager::Get().GetConsoleHistory(TEXT("Cling"), Out);
}

bool FClingCommandExecutor::Exec(const TCHAR* Input)
{
	SCOPED_NAMED_EVENT(Cling_EXEC, FColor::Red);
	IConsoleManager::Get().AddConsoleHistoryEntry(TEXT("Cling"), Input);
	UE_LOG(LogTemp, Log, TEXT("%s"), Input);
	FClingRuntimeModule& Runtime = FClingRuntimeModule::Get();
	const FString Source(Input);
	if (Source.StartsWith(TEXT(".r")))
	{
		Runtime.RestartConsoleInterpreter();
		return true;
	}
	const FClingInterpreterExecutionResult Result = Runtime.ProcessConsoleInput(Source);
	if (!Result.bSuccess)
	{
		UE_LOG(LogTemp, Error, TEXT("%s"), *Result.Diagnostics);
	}
	if (!Result.Output.IsEmpty())
	{
		UE_LOG(LogTemp, Log, TEXT("%s"), *Result.Output);
	}
	return true;
}

bool FClingCommandExecutor::AllowHotKeyClose() const
{
	return true;
}

bool FClingCommandExecutor::AllowMultiLine() const
{
	return true;
}

FInputChord FClingCommandExecutor::GetHotKey() const
{
#if WITH_EDITOR
	return FGlobalEditorCommonCommands::Get().OpenConsoleCommandBox->GetActiveChord(EMultipleKeyBindingIndex::Primary).Get();
#else
	return FInputChord();
#endif
}

FInputChord FClingCommandExecutor::GetIterateExecutorHotKey() const
{
#if WITH_EDITOR
	return FGlobalEditorCommonCommands::Get().SelectNextConsoleExecutor->GetActiveChord(EMultipleKeyBindingIndex::Primary).Get();
#else
	return FInputChord();
#endif
}
#if ENGINE_MAJOR_VERSION==5 && ENGINE_MINOR_VERSION>=5
void FClingCommandExecutor::GetSuggestedCompletions(const TCHAR* Input, TArray<FConsoleSuggestion>& Out)
{
}
#endif
#undef LOCTEXT_NAMESPACE
