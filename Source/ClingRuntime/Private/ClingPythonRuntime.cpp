#include "ClingPythonRuntime.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "Internationalization/Culture.h"
#include "Internationalization/Internationalization.h"
#include "Misc/Paths.h"

namespace ClingPython
{
FString ConfiguredPath(const FString& Profile)
{
	if (!Profile.IsEmpty()) return Profile;
	FString Path = FPlatformMisc::GetEnvironmentVariable(TEXT("UECLING_PYTHON"));
	Path.TrimStartAndEndInline();
	Path.TrimQuotesInline();
	FPaths::NormalizeFilename(Path);
	return Path;
}

static bool IsCandidatePath(FString Path)
{
	FPaths::NormalizeFilename(Path);
	// The Store's app execution alias may launch interactive setup and leave
	// the Editor with a live handle but no Python service.
	return !Path.IsEmpty() && !FPaths::IsRelative(Path) && Path.EndsWith(TEXT(".exe")) &&
		!Path.Contains(TEXT("/Microsoft/WindowsApps/")) && !Path.Contains(TEXT("\""));
}

bool IsExecutable(const FString& Path)
{
	return IsCandidatePath(Path) && IFileManager::Get().FileSize(*Path) > 0;
}

TArray<FString> Candidates(const FString& Configured, const FString& Engine, const FString& SearchPath)
{
	if (!Configured.IsEmpty()) return { Configured };
	const FString Root = Engine / TEXT("Binaries/ThirdParty/Python3");
	TArray<FString> Result, Versions;
	IFileManager::Get().FindFiles(Versions, *(Root / TEXT("3.*")), false, true);
	Versions.Sort([](const FString& A, const FString& B)
	{
		return FCString::Atoi(*A.Mid(2)) > FCString::Atoi(*B.Mid(2));
	});
	for (const FString& Version : Versions)
	{
		if (Version.StartsWith(TEXT("3.")) && Version.Mid(2).IsNumeric() && FCString::Atoi(*Version.Mid(2)) >= 11)
			Result.Add(Root / Version / TEXT("Win64/python.exe"));
	}
	Result.Add(Root / TEXT("Win64/python.exe")); // UE 5.8
	TArray<FString> Entries;
	SearchPath.ParseIntoArray(Entries, TEXT(";"), true);
	for (FString& Directory : Entries)
	{
		Directory.TrimStartAndEndInline();
		Directory.TrimQuotesInline();
		if (Directory.IsEmpty()) continue;
		FString Path = Directory / TEXT("python.exe");
		FPaths::NormalizeFilename(Path);
		// Defer filesystem checks until this candidate is actually needed.
		if (IsCandidatePath(Path)) Result.AddUnique(MoveTemp(Path));
	}
	return Result;
}

FString Failure(const FString& Path, bool bTimeout, const FString& Log)
{
	const bool Zh = FInternationalization::Get().GetCurrentLanguage()->GetTwoLetterISOLanguageName() == TEXT("zh");
	FString Message = bTimeout
		? (Zh ? TEXT("Python 编译服务启动超时。") : TEXT("Python build service startup timed out. "))
		: (Zh ? TEXT("找不到可用的 Python 编译服务。") : TEXT("Could not start a usable Python build service. "));
	Message += Zh ? TEXT("请检查引擎自带的 Python，或将 UECLING_PYTHON 指向 Python 3.11 或更新版本的 python.exe。项目显式配置的路径优先。")
		: TEXT("Check the engine Python or set UECLING_PYTHON to a Python 3.11+ python.exe. Explicit profile paths take precedence.");
	if (!Path.IsEmpty()) Message += TEXT(" ") + Path;
	if (!Log.IsEmpty() && FPaths::FileExists(Log)) Message += TEXT("  ") + Log;
	return Message;
}
}
#endif
