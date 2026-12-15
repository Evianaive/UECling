
#include "ClingCommandExecutor.h"
#include "Asset/ClingScriptIncludes.h"
#include "ClingEditorSetting.h"
#include "ClingRuntime.h"
#include "Toolkits/GlobalEditorCommonCommands.h"

#define LOCTEXT_NAMESPACE "ClingCommandExecutor"

namespace
{
// The Output Log can submit text without accepting a suggestion. Use the same
// expansion for Enter, pasted text and Tab, before the Worker receives a cell.
bool ExpandClingInput(FString& Source)
{
	if (!GetDefault<UClingEditorSetting>()->bConsoleAutoInclude) return false;
	const auto Edit = ClingTypedScriptAssets::FindConsoleIncludes(Source);
	if (!Edit.Count) return false;
	Source.InsertAt(Edit.Offset, Edit.Insert);
	return true;
}
}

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
	return LOCTEXT("ClingCommandExecutorDescription", "Compile C++ in a Worker and run it in this Editor");
}

FText FClingCommandExecutor::GetHintText() const
{
	return GetDefault<UClingEditorSetting>()->bConsoleAutoInclude
		? LOCTEXT("ClingCommandAutoIncludeHint", "C++ with auto include  |  Tab to expand  |  .r to reset")
		: LOCTEXT("ClingCommandHint", "Enter C++  |  .r to reset");
}

#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
void FClingCommandExecutor::GetAutoCompleteSuggestions(const TCHAR* Input, TArray<FString>& Out)
{
	FString Source(Input);
	if (ExpandClingInput(Source)) Out.Add(MoveTemp(Source));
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
	FClingRuntimeModule& Runtime = FClingRuntimeModule::Get();
	FString Source(Input);
	if (Source.StartsWith(TEXT(".r")))
	{
		UE_LOG(LogTemp, Log, TEXT("%s"), Input);
		Runtime.RestartConsoleInterpreter();
		return true;
	}
	ExpandClingInput(Source);
	UE_LOG(LogTemp, Log, TEXT("%s"), *Source);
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
	FString Source(Input);
	if (ExpandClingInput(Source))
	{
		Out.Emplace(MoveTemp(Source), LOCTEXT("ClingIncludePreview",
			"Tab inserts the headers. Enter runs the expanded command and keeps your input in the history.").ToString());
	}
}
#endif
#undef LOCTEXT_NAMESPACE
