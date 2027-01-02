#include "ClingScriptCompileOptions.h"
#include "ClingSetting.h"
#include "HAL/PlatformMisc.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"

const FClingScriptCompileOptions& FClingScriptCompileOptions::Get()
{
	static const auto Options = Resolve(*GetDefault<UClingSetting>(), FCommandLine::Get(), FPlatformMisc::NumberOfCores(),
		FPlatformMisc::GetEnvironmentVariable(TEXT("UECLING_EDITOR_PCM_GRAPH")));
	return Options;
}

int32 FClingScriptCompileOptions::EditParentLimit(uint64 FreePhysical, uint64 FreeCommit)
{
	const uint64 Headroom = FMath::Min(FreePhysical, FreeCommit);
	constexpr uint64 GiB = 1024ull * 1024 * 1024;
	if (Headroom < 2 * GiB) return 0;
	// Budget one extra slot per 4 GiB of available memory. At most two
	// slots are populated speculatively, the rest require a verified edit.
	return FMath::Clamp<int32>(static_cast<int32>(Headroom / (4 * GiB)), 1, 8);
}

FString FClingScriptCompileOptions::EditorCacheDirectory() const
{
	FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/NativeEditor/Win64_Editor"));
	if (EditorGraph != TEXT("off")) Root /= TEXT("Graph-") + EditorGraph;
	return Root / TEXT("cache");
}

FClingScriptCompileOptions FClingScriptCompileOptions::Resolve(const UClingSetting& Settings, const TCHAR* Args, int32 Cores,
	FString EnvironmentGraph)
{
	FClingScriptCompileOptions Out;
#if WITH_EDITOR && PLATFORM_WINDOWS
	auto Has = [Args](const TCHAR* Flag) { return FParse::Param(Args, Flag); };
	if (Has(TEXT("UEClingSafeScriptCompile"))) return Out;
	EnvironmentGraph.TrimStartAndEndInline();
	EnvironmentGraph.ToLowerInline();
	if (EnvironmentGraph == TEXT("observed") || EnvironmentGraph == TEXT("direct")) Out.EditorGraph = EnvironmentGraph;
	else if (EnvironmentGraph.IsEmpty())
	{
		if (Settings.EditorPcmGraph == EClingEditorPcmGraph::Direct) Out.EditorGraph = TEXT("direct");
		if (Settings.EditorPcmGraph == EClingEditorPcmGraph::Observed) Out.EditorGraph = TEXT("observed");
	}
	if (Has(TEXT("UEClingNoScriptDLLCache"))) return Out;

	int32 Jobs = Settings.ScriptInputCheckJobs == 0 ? 4 : Settings.ScriptInputCheckJobs;
	// Preserve the command-line convention: explicit 0 and 1 are serial.
	FParse::Value(Args, TEXT("UEClingScriptCheckJobs="), Jobs);
	Out.CheckJobs = FMath::Clamp(Jobs, 1, FMath::Clamp(Cores / 2, 1, 8));
	Out.bBatchDLLs = (Settings.bBatchScriptDLLs || Has(TEXT("UEClingBatchScriptDLLs"))) &&
		!Has(TEXT("UEClingNoBatchScriptDLLs"));
	if (Has(TEXT("UEClingNoScriptMethodReuse"))) return Out;

	const bool bForce = Has(TEXT("UEClingWarmScriptModules"));
	Out.bPreloadModules = (Settings.bPreloadScriptModules || bForce) && !Has(TEXT("UEClingNoWarmScriptModules"));
	Out.bPrewarmTemplates = Out.bPreloadModules && (Settings.bPrewarmScriptTemplates || bForce) &&
		!Has(TEXT("UEClingNoScriptTemplateWarm"));
	Out.bPrepareContainers = (Settings.bPrepareScriptContainers || bForce) &&
		!Has(TEXT("UEClingNoScriptContainerWarm")) && !Has(TEXT("UEClingNoTemplatePCM")) && !Has(TEXT("UEClingNoScriptPCM"));
	Out.bReuseConstructor = (Settings.bReuseScriptConstructor || bForce) && !Has(TEXT("UEClingNoScriptConstructorReuse"));
#endif
	return Out;
}

#if WITH_EDITOR && PLATFORM_WINDOWS && WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptCompileOptionsTest, "UECling.ScriptBlueprint.CompileOptions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptCompileOptionsTest::RunTest(const FString&)
{
	auto* Settings = NewObject<UClingSetting>();
	Settings->ScriptInputCheckJobs = 0;
	Settings->bPreloadScriptModules = Settings->bPrewarmScriptTemplates = true;
	Settings->bReuseScriptConstructor = Settings->bPrepareScriptContainers = Settings->bBatchScriptDLLs = true;
	auto Read = [&](const TCHAR* Args, int32 Cores = 12)
	{
		return FClingScriptCompileOptions::Resolve(*Settings, Args, Cores);
	};
	TestEqual(TEXT("Automatic limit"), Read(TEXT("")).CheckJobs, 4);
	constexpr uint64 GiB = 1024ull * 1024 * 1024;
	TestEqual(TEXT("Preserve commit"), FClingScriptCompileOptions::EditParentLimit(10 * GiB, GiB), 0);
	TestEqual(TEXT("Preserve memory"), FClingScriptCompileOptions::EditParentLimit(GiB, 10 * GiB), 0);
	TestEqual(TEXT("One edit parent"), FClingScriptCompileOptions::EditParentLimit(2 * GiB, 12 * GiB), 1);
	TestEqual(TEXT("Two edit parents"), FClingScriptCompileOptions::EditParentLimit(9 * GiB, 8 * GiB), 2);
	TestEqual(TEXT("Limited by physical memory"), FClingScriptCompileOptions::EditParentLimit(16 * GiB, 60 * GiB), 4);
	TestEqual(TEXT("Limited by commit"), FClingScriptCompileOptions::EditParentLimit(80 * GiB, 12 * GiB), 3);
	TestEqual(TEXT("Bound edit parents"), FClingScriptCompileOptions::EditParentLimit(80 * GiB, 64 * GiB), 8);
	Settings->EditorPcmGraph = EClingEditorPcmGraph::Direct;
	TestTrue(TEXT("Direct cache"), Read(TEXT("")).EditorCacheDirectory().EndsWith(TEXT("/Graph-direct/cache")));
	TestTrue(TEXT("Safe cache"), Read(TEXT("-UEClingSafeScriptCompile")).EditorCacheDirectory().EndsWith(TEXT("/Win64_Editor/cache")));
	TestEqual(TEXT("Environment overrides project"),
		FClingScriptCompileOptions::Resolve(*Settings, TEXT(""), 8, TEXT(" Observed ")).EditorGraph, FString(TEXT("observed")));
	TestEqual(TEXT("Only named cache layouts"),
		FClingScriptCompileOptions::Resolve(*Settings, TEXT(""), 8, TEXT("../bad")).EditorGraph, FString(TEXT("off")));
	TestEqual(TEXT("Small CPU"), Read(TEXT(""), 2).CheckJobs, 1);
	TestEqual(TEXT("Physical cores"), Read(TEXT("-UEClingScriptCheckJobs=8"), 6).CheckJobs, 3);
	TestEqual(TEXT("Hard limit"), Read(TEXT("-UEClingScriptCheckJobs=14"), 32).CheckJobs, 8);
	TestEqual(TEXT("Explicit serial"), Read(TEXT("-UEClingScriptCheckJobs=0")).CheckJobs, 1);
	const auto Notebook = Read(TEXT("-UEClingExperimentalMemoryLink"));
	TestTrue(TEXT("Notebook linker does not disable script DLLs"), Notebook.bBatchDLLs && Notebook.bReuseConstructor);
	for (const TCHAR* Flag : {TEXT("-UEClingSafeScriptCompile"), TEXT("-UEClingNoScriptDLLCache")})
	{
		const auto O = Read(*(FString(Flag) + TEXT(" -UEClingWarmScriptModules -UEClingBatchScriptDLLs -UEClingScriptCheckJobs=6")));
		TestFalse(Flag, O.bPreloadModules || O.bPrewarmTemplates || O.bReuseConstructor || O.bPrepareContainers || O.bBatchDLLs || O.CheckJobs != 1);
	}
	const auto C = Read(TEXT("-UEClingNoWarmScriptModules"));
	TestTrue(TEXT("Constructor independent"), !C.bPreloadModules && !C.bPrewarmTemplates && C.bReuseConstructor && C.bPrepareContainers);
	const auto P = Read(TEXT("-UEClingNoScriptConstructorReuse -UEClingNoScriptTemplateWarm -UEClingNoBatchScriptDLLs -UEClingNoTemplatePCM"));
	TestTrue(TEXT("Preload only"), P.bPreloadModules && !P.bPrewarmTemplates && !P.bReuseConstructor && !P.bBatchDLLs && !P.bPrepareContainers);
	Settings->bPreloadScriptModules = Settings->bBatchScriptDLLs = false;
	Settings->ScriptInputCheckJobs = 3;
	const auto Config = Read(TEXT(""));
	TestTrue(TEXT("Project overrides"), Config.CheckJobs == 3 && !Config.bPreloadModules && !Config.bPrewarmTemplates && !Config.bBatchDLLs);
	const auto Forced = Read(TEXT("-UEClingWarmScriptModules -UEClingBatchScriptDLLs -UEClingNoScriptContainerWarm"));
	TestTrue(TEXT("Explicit opt-in"), Forced.bPreloadModules && Forced.bPrewarmTemplates && Forced.bBatchDLLs && !Forced.bPrepareContainers);
	return true;
}
#endif
