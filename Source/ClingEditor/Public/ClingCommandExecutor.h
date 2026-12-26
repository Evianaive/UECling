#pragma once
#include "HAL/IConsoleManager.h"

/**
 * Executor for "Cling" commands
 */
class FClingCommandExecutor : public IConsoleCommandExecutor
{
public:
	FClingCommandExecutor();
	virtual ~FClingCommandExecutor() override;
	void OnConsoleCommitted(const FString& Source);
	static FName StaticName();
	virtual FName GetName() const override;
	virtual FText GetDisplayName() const override;
	virtual FText GetDescription() const override;
	virtual FText GetHintText() const override;
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
	virtual void GetAutoCompleteSuggestions(const TCHAR* Input, TArray<FString>& Out) override;
#endif
	virtual void GetExecHistory(TArray<FString>& Out) override;
	virtual bool Exec(const TCHAR* Input) override;
	virtual bool AllowHotKeyClose() const override;
	virtual bool AllowMultiLine() const override;
	virtual FInputChord GetHotKey() const override;
	virtual FInputChord GetIterateExecutorHotKey() const override;
#if ENGINE_MAJOR_VERSION==5 && ENGINE_MINOR_VERSION>=5
	virtual void GetSuggestedCompletions(const TCHAR* Input, TArray<FConsoleSuggestion>& Out) override;
#endif
private:
	class FBridge;
	TUniquePtr<FBridge> Bridge;
};
