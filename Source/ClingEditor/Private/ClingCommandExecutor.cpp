
#include "ClingCommandExecutor.h"
#include "CppInterOp/CppInterOp.h"
#include "ClingRuntime.h"
#include "Algo/Sort.h"
#include "Toolkits/GlobalEditorCommonCommands.h"

#define LOCTEXT_NAMESPACE "ClingCommandExecutor"

FClingCommandExecutor::FClingCommandExecutor(CppImpl::CppInterpWrapper& InInterpreter)
	:Interpreter(InInterpreter)
{	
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
	return LOCTEXT("ClingCommandExecutorDescription", "Execute Cpp scripts");
}

FText FClingCommandExecutor::GetHintText() const
{
	return LOCTEXT("ClingCommandExecutorHintText", "Enter Cpp Script");
}

void FClingCommandExecutor::GetAutoCompleteSuggestions(const TCHAR* Input, TArray<FString>& Out)
{
	Out.Reset();
	if (!Input || !Interpreter.IsValid())
	{
		return;
	}

	const FString InputString(Input);
	FString Prefix;
	int32 PrefixStart = InputString.Len() - 1;
	while (PrefixStart >= 0)
	{
		const TCHAR Char = InputString[PrefixStart];
		if (!FChar::IsAlnum(Char) && Char != TEXT('_') && Char != TEXT(':') && Char != TEXT('.'))
		{
			break;
		}
		--PrefixStart;
	}
	Prefix = InputString.Mid(PrefixStart + 1);

	const FString RequestSource = InputString + TEXT("\n");
	const int32 CompleteColumn = FMath::Max(1, InputString.Len() + 1);

	TSet<FString> SeenSuggestions;

	Interpreter.CodeComplete([&Out, &SeenSuggestions](const char* const* Suggestions, size_t Count)
	{
		for (size_t Index = 0; Index < Count; ++Index)
		{
			if (!Suggestions[Index])
			{
				continue;
			}
			FString Suggestion = UTF8_TO_TCHAR(Suggestions[Index]);
			Suggestion = Suggestion.TrimStartAndEnd();
			if (!Suggestion.IsEmpty() && !SeenSuggestions.Contains(Suggestion))
			{
				SeenSuggestions.Add(Suggestion);
				Out.Add(Suggestion);
			}
		}
	}, TCHAR_TO_ANSI(*RequestSource), 1U, static_cast<unsigned>(CompleteColumn));

	auto ExtractSymbolPrefix = [](const FString& InPrefix) -> FString
	{
		int32 DotIndex = INDEX_NONE;
		InPrefix.FindLastChar(TEXT('.'), DotIndex);

		const int32 ScopeIndex = InPrefix.Find(TEXT("::"), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
		const int32 StartIndex = FMath::Max(DotIndex == INDEX_NONE ? 0 : DotIndex + 1, ScopeIndex == INDEX_NONE ? 0 : ScopeIndex + 2);
		return InPrefix.Mid(StartIndex);
	};

	const FString SymbolPrefix = ExtractSymbolPrefix(Prefix);

	if (FClingSemanticInfoProvider* Provider = FClingRuntimeModule::Get().GetSemanticInfoProvider(Interpreter))
	{
		if (!SymbolPrefix.IsEmpty())
		{
			TArray<FString> SymbolFallbacks;
			for (const FString& Symbol : Provider->GetAllKnownSymbols())
			{
				if (!Symbol.IsEmpty() && Symbol.StartsWith(SymbolPrefix))
				{
					SymbolFallbacks.Add(Symbol);
				}
			}

			SymbolFallbacks.Sort();
			for (const FString& Symbol : SymbolFallbacks)
			{
				if (!SeenSuggestions.Contains(Symbol))
				{
					SeenSuggestions.Add(Symbol);
					Out.Add(Symbol);
				}
			}
		}
	}

	if (!SymbolPrefix.IsEmpty() && Out.Num() > 1)
	{
		TArray<FString> PrefixMatches;
		TArray<FString> Remaining;
		PrefixMatches.Reserve(Out.Num());
		Remaining.Reserve(Out.Num());

		for (const FString& Suggestion : Out)
		{
			if (Suggestion.StartsWith(SymbolPrefix))
			{
				PrefixMatches.Add(Suggestion);
			}
			else
			{
				Remaining.Add(Suggestion);
			}
		}

		Out.Reset(Out.Num());
		Out.Append(PrefixMatches);
		Out.Append(Remaining);
	}
}

void FClingCommandExecutor::GetExecHistory(TArray<FString>& Out)
{
	IConsoleManager::Get().GetConsoleHistory(TEXT("Cling"), Out);
}

	bool FClingCommandExecutor::Exec(const TCHAR* Input)
{
	SCOPED_NAMED_EVENT(Cling_EXEC, FColor::Red);
	IConsoleManager::Get().AddConsoleHistoryEntry(TEXT("Cling"), Input);
	UE_LOG(LogTemp, Log, TEXT("%s"), Input);
	FString InputString = Input;
	if(InputString.StartsWith(".r"))
	{
		if(RestartInterpreter.IsBound())
			Interpreter = RestartInterpreter.Execute();
		return true;
	}
	// else if(InputString.StartsWith(".pch"))
	// {
	// 	FString Left,Right;
	// 	InputString.Split(" ",&Left,&Right);
	// 	while(Right.StartsWith(" "))
	// 		Right.RemoveAt(0);
	// 	Right.Split(" ",&Left,&Right);
	// 	::GeneratePCH(Interpreter,
	// 		StringCast<ANSICHAR>(*Left).Get(),
	// 		StringCast<ANSICHAR>(*Right).Get());
	// }
	// else
	// {
	// 	::ProcessCommand(Interpreter,TCHAR_TO_ANSI(Input),nullptr);	
	// }
	
	Interpreter.BeginStdStreamCapture(CppImpl::CaptureStreamKind::kStdErr);
	int32 CompilationResult = Interpreter.Process(TCHAR_TO_ANSI(Input));
	auto CompileResultCallBack = CompilationResult==0
	?[](const char* Result){}
	:[](const char* Result)
	{
		UE_LOG(LogTemp,Error,TEXT("%hs"),Result)
	};
	Interpreter.EndStdStreamCapture(CompileResultCallBack);
	if (CompilationResult == 0)
	{
		if (FClingSemanticInfoProvider* Provider = FClingRuntimeModule::Get().GetSemanticInfoProvider(Interpreter))
		{
			Provider->Refresh(Interpreter);
			Provider->RefreshSemanticHighlightKinds(Interpreter, InputString);
		}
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
	TArray<FString> Suggestions;
	GetAutoCompleteSuggestions(Input, Suggestions);
	for (const FString& Suggestion : Suggestions)
	{
		Out.Emplace(Suggestion, Suggestion);
	}
}
#endif
#undef LOCTEXT_NAMESPACE
