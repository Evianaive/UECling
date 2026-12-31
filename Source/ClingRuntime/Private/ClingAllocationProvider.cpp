#include "ClingAllocationProvider.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "Interfaces/IPluginManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Windows/WindowsHWrapper.h"
#include <algorithm>

namespace ClingAllocation
{
bool Resolve(FString& Library, FString& OutError, bool bMemoryLink)
{
	Library.Reset();
#if !PLATFORM_CPU_ARM_FAMILY && !FORCE_ANSI_ALLOCATOR
	// A stale prebuilt plugin may only export five overloads.
	HMODULE Module = ::GetModuleHandleW(L"UnrealEditor-ClingLoadModule.dll");
	if (!Module)
	{
		OutError = TEXT("ClingLoadModule is unavailable. Build and restart the Win64 Development Editor target.");
		return false;
	}
	TArray<uint8> Archive;
	const auto Contains = [&Archive](const ANSICHAR* Name, SIZE_T Bytes)
	{
		if (static_cast<SIZE_T>(Archive.Num()) < Bytes)
		{
			return false;
		}
		const auto* Begin = reinterpret_cast<const ANSICHAR*>(Archive.GetData());
		const auto* End = Begin + Archive.Num();
		return std::search(Begin, End, Name, Name + Bytes) != End;
	};
	if (!bMemoryLink)
	{
		const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
		if (!Plugin)
		{
			OutError = TEXT("Cannot find the UECling plugin directory.");
			return false;
		}
		Library = FPaths::ConvertRelativePathToFull(Plugin->GetBaseDir() /
			TEXT("Intermediate/Build/Win64/x64/UnrealEditor/Development/ClingLoadModule/UnrealEditor-ClingLoadModule.lib"));
		static constexpr ANSICHAR Owner[] = "UnrealEditor-ClingLoadModule.dll";
		if (!FFileHelper::LoadFileToArray(Archive, *Library) || Archive.Num() < 8 ||
			FMemory::Memcmp(Archive.GetData(), "!<arch>\n", 8) != 0 || !Contains(Owner, sizeof(Owner)))
		{
			OutError = TEXT("Rebuild UECling. Missing or invalid allocation import library: ") + Library;
			return false;
		}
		// Keep the JIT exports, but reject old import libraries that can
		// supply another DLL's thread-local initialization state.
		for (const ANSICHAR* Import : { "__imp__tls_index", "__imp___tlregdtor", "__imp__Init_thread_abort",
			"__imp__Init_thread_epoch", "__imp__Init_thread_footer", "__imp__Init_thread_header" })
		{
			if (Contains(Import, FCStringAnsi::Strlen(Import) + 1))
			{
				OutError = FString::Printf(
					TEXT("Rebuild UECling and restart the Editor. The allocation library must not supply DLL-local CRT symbol %s."),
					ANSI_TO_TCHAR(Import));
				return false;
			}
		}
	}
	struct FOperatorName
	{
		const ANSICHAR* Export;
		const ANSICHAR* Import;
		SIZE_T ImportBytes;
	};
	static constexpr FOperatorName Symbols[] = {
#define UECLING_WIN64_OPERATOR(Name) { Name, "__imp_" Name, sizeof("__imp_" Name) },
#include "ClingWin64Operators.inl"
#undef UECLING_WIN64_OPERATOR
	};
	static_assert(UE_ARRAY_COUNT(Symbols) == 24);
	for (const FOperatorName& Name : Symbols)
	{
		if (!::GetProcAddress(Module, Name.Export) || (!bMemoryLink && !Contains(Name.Import, Name.ImportBytes)))
		{
			OutError = FString::Printf(TEXT("Missing UE allocation operator %s. Rebuild UECling and restart the Editor."),
				ANSI_TO_TCHAR(Name.Export));
			return false;
		}
	}
#endif
	return true;
}

void Prepend(TArray<FString>& Arguments, const FString& Library, int32 FirstLibrary)
{
	if (Library.IsEmpty())
	{
		return;
	}
	// UBT may refer to the same library through an Intermediate junction.
	const FString Provider = FPaths::GetCleanFilename(Library);
	Arguments.RemoveAll([&Provider](const FString& Item)
	{
		return FPaths::GetCleanFilename(Item).Equals(Provider, ESearchCase::IgnoreCase);
	});
	Arguments.Insert(Library, FirstLibrary);
}
}
#endif
