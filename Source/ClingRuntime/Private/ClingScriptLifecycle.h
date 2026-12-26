#pragma once

#include "ClingFileScriptWorkspace.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "Modules/ModuleInterface.h"

namespace ClingFileScripts::Lifecycle
{
bool HasModule();
TArray<FString> ServicesToRestart(TConstArrayView<FSourceClass> Classes);
void Stop();

class FUpdate final : public FNoncopyable
{
public:
	explicit FUpdate(const bool& InIncomplete) : bIncomplete(InIncomplete) {}
	~FUpdate();
	FPackageChange Change;
	bool Begin(void* Handle, FString& Error);
	void Commit();

private:
	const bool& bIncomplete;
	TUniquePtr<IModuleInterface> Staged;
	bool bBegan = false;
	bool bWasStarted = false;
};
}
#endif
