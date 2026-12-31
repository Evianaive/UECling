#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingFileScriptCompiler.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingInterpreterSession.h"
#include "ClingInterpreterWorker.h"
#include "ClingMethodSignature.h"
#include "ClingNativePcm.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Registry/PtrRegistry.h"
#include "UObject/Class.h"
#include "UObject/UnrealType.h"
#include "UObject/UObjectGlobals.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingTypedRegistryTest, "UECling.Integration.TypedRegistry",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingTypedRegistryTest::RunTest(const FString&)
{
	FName Key(TEXT("UECling.Automation.TypedRegistry"));
	void (*RawRegister)(const FName&, void*) = &FPtrRegistry::Register;
	void* Previous = FPtrRegistry::Get(Key);
	static int32 First = 1;
	static int32 Second = 2;
	FPtrRegistry::Register(Key, &First);
	TestTrue(TEXT("Read the name entry as a typed pointer"), FPtrRegistry::Get<int32>(Key) == &First);
	FPtrRegistry::Register(TEXT("UECling.Automation.TypedRegistry"), &Second);
	TestTrue(TEXT("Literal and FName access the same entry"), FPtrRegistry::Get(Key) == &Second);
	TestTrue(TEXT("Read by literal"), FPtrRegistry::Get<int32>(TEXT("UECling.Automation.TypedRegistry")) == &Second);
	RawRegister(Key, Previous);
	TestTrue(TEXT("Raw registration still works"), FPtrRegistry::Get(Key) == Previous);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingEditorModuleInputsTest, "UECling.Integration.EditorModuleInputs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingEditorModuleInputsTest::RunTest(const FString&)
{
	TArray<FString> Args;
	for (const TCHAR* Module : {TEXT("Core"), TEXT("CoreUObject"), TEXT("Engine"), TEXT("SlateCore"), TEXT("Slate"),
		TEXT("UMG"), TEXT("ApplicationCore"), TEXT("InputCore"), TEXT("RenderCore"), TEXT("RHI"), TEXT("UnrealEd"),
		TEXT("Projects"), TEXT("DeveloperSettings"), TEXT("Json")})
	{
		Args.Add(TEXT("-I"));
		Args.Add(TEXT("Engine/") + FString(Module) + TEXT("/Public"));
		Args.Add(TEXT("-D") + FString(Module).ToUpper() + TEXT("_API=DLLIMPORT"));
	}
	FString Detail;
	TestTrue(TEXT("Complete editor environment"), !FClingInterpreterWorker::MissingEditorModule(Args, &Detail) && Detail.IsEmpty());
	Args.Remove(TEXT("-DUMG_API=DLLIMPORT"));
	TestTrue(TEXT("Missing import macro"), FClingInterpreterWorker::MissingEditorModule(Args, &Detail) && Detail == TEXT("-DUMG_API=DLLIMPORT"));
	Args.Remove(TEXT("Engine/UMG/Public"));
	TestTrue(TEXT("Both inputs missing"), FClingInterpreterWorker::MissingEditorModule(Args, &Detail) &&
		Detail.Contains(TEXT("UMG/Public")) && Detail.Contains(TEXT("-DUMG_API=DLLIMPORT")));
	Args.Add(TEXT("-DUMG_API=DLLIMPORT"));
	TestTrue(TEXT("Missing public headers"), FClingInterpreterWorker::MissingEditorModule(Args, &Detail) && Detail == TEXT("UMG/Public"));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativeEditorPcmTest, "UECling.Integration.NativeEditorPCM",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativeEditorPcmTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingNativePcmTest")) &&
		!FParse::Param(FCommandLine::Get(), TEXT("UEClingNativeEditorPCM")))
	{
		AddInfo(TEXT("Run with -ClingNativePcmTest in a disposable project with no file scripts."));
		return true;
	}
	ClingFileScripts::FNotebookEnvironment Environment;
	if (!TestFalse(TEXT("No file package required"), ClingFileScripts::GetNotebookEnvironment(Environment))) return false;
	const FString Root = FPaths::ProjectSavedDir() / TEXT("UECling/NativeEditor/Win64_Editor");
	const bool bHadCache = IFileManager::Get().DirectoryExists(*Root);
	const FString Preview = FClingInterpreterSession::PreviewMethodCompiler();
	if (FParse::Param(FCommandLine::Get(), TEXT("UEClingLegacyPCH")))
	{
		TestFalse(TEXT("Explicit legacy selection bypasses independent PCM"), Preview.StartsWith(TEXT("PCM")));
		TestEqual(TEXT("Legacy preview creates no cache"), IFileManager::Get().DirectoryExists(*Root), bHadCache);
		return true;
	}
	if (!TestTrue(TEXT("Preview selects the native PCM path"), Preview.StartsWith(TEXT("PCM")))
		|| !TestEqual(TEXT("Preview creates no cache"), IFileManager::Get().DirectoryExists(*Root), bHadCache)) return false;
	FString Error;
	auto Session = FClingInterpreterSession::Create(EClingInterpreterBackend::ExternalWorker, TEXT("Default"), Error);
	if (!Session.IsValid())
	{
		AddError(Error);
		return false;
	}
	if (!TestTrue(TEXT("Independent environment"), Session.GetCompilerDetail().Contains(TEXT("independently prepared"))))
		return false;
	const auto First = Session.Process(TEXT("#include \"CoreMinimal.h\"\n#include \"Blueprint/UserWidget.h\"\n"
		"int NativeCell(UUserWidget* Self, int V) { TArray<int> Values{V}; "
		"return Self && Self->GetWidgetFromName(NAME_None) ? -1 : Values[0] + int(sizeof(FVector)); }\n"));
	if (!First.bSuccess)
	{
		AddError(First.Diagnostics);
		return false;
	}
	int64 Value = 0;
	if (!Session.EvaluateInteger(TEXT("NativeCell(nullptr, 7)"), Value, Error))
	{
		AddError(Error);
		return false;
	}
	TestEqual(TEXT("Later cell sees template, ABI and UMG declaration"), Value, int64(31));
	TestFalse(TEXT("A native session never publishes a file script"), ClingFileScripts::GetNotebookEnvironment(Environment));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingIndexWarmupTest, "UECling.Integration.IndexWarmup",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingIndexWarmupTest::RunTest(const FString&)
{
	IFileManager& Files = IFileManager::Get();
	const FString Folder = FPaths::ProjectSavedDir() / TEXT("Automation/ClingIndex") / FGuid::NewGuid().ToString();
	const FString Receipt = Folder / (FString::ChrN(64, TEXT('a')) + TEXT(".txt"));
	TestFalse(TEXT("Fresh project"), ClingPcm::HasLocalScript(Folder));
	if (!TestTrue(TEXT("Create test directory"), Files.MakeDirectory(*Folder, true))) return false;
	ON_SCOPE_EXIT
	{
		Files.Delete(*Receipt);
		Files.DeleteDirectory(*Folder);
	};
	TestFalse(TEXT("No accepted assets"), ClingPcm::HasLocalScript(Folder));
	auto Check = [&](const TCHAR* Case, const FString& Contents, bool bExpected)
	{
		if (TestTrue(TEXT("Write test receipt"), FFileHelper::SaveStringToFile(Contents, *Receipt)))
			TestEqual(Case, ClingPcm::HasLocalScript(Folder), bExpected);
	};
	Check(TEXT("Truncated receipt"), TEXT("not-an-object"), false);
	Check(TEXT("Oversized receipt"), FString::ChrN(4097, TEXT('x')), false);
	Check(TEXT("Deleted asset"), TEXT("/Game/ClingGone_1231/Removed.Removed"), false);
	// Use a real mounted package without needing to load or modify an asset.
	Check(TEXT("Existing asset"), TEXT("/Engine/EngineResources/DefaultTexture.DefaultTexture"), true);
	TestFalse(TEXT("A receipt alone cannot supply the PCM surface"), ClingNativePcm::HasCachedSurface(Folder, true));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingPcmSourceTest, "UECling.Integration.PCMSelection",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingPcmSourceTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingNativePcmTest")))
	{
		AddInfo(TEXT("Run with -ClingNativePcmTest in a disposable Editor project."));
		return true;
	}
	using namespace ClingNativePcm;
	FEnvironment File;
	FString Detail;
	if (FParse::Param(FCommandLine::Get(), TEXT("UEClingLegacyPCH")))
	{
		return TestTrue(TEXT("Legacy disables independent preparation even when preferred"),
			SelectDefault(File, Detail) == ESource::Profile);
	}
	// Use real pins, libraries and macros as a compatible file offer without
	// changing the live package, its watcher or the production adoption state.
	if (!ClingFileScripts::PrepareNativeEditorEnvironment(File, Detail))
	{
		AddError(Detail);
		return false;
	}
	const auto Expected = FParse::Param(FCommandLine::Get(), TEXT("UEClingPreferNativePCM"))
		? ESource::Native : ESource::File;
	TestTrue(TEXT("Fixture passes actual file validation"), IsUsable(File, Detail));
	TestTrue(TEXT("Both available before preparation"), SelectDefault(File, Detail) == Expected);
	TestTrue(TEXT("File arrived during preparation"), SelectDefault(File, Detail, true) == Expected);
	// A file package need not import every module made available by the Worker.
	// The SBP producer still has to verify the libraries for its extra PCMs.
	FEnvironment Minimal = File;
	Minimal.Libraries.Reset();
	FClingMethodSource Source;
	Source.NativeIncludes = TEXT("#include \"Components/NativeWidgetHost.h\"\n");
	const FString Request = ScriptRequest(&Source, Minimal, false);
	const auto Imports = FClingInterpreterWorker::ResolveLinkLibraries({});
	TestFalse(TEXT("Worker has Editor libraries"), Imports.IsEmpty());
	TestTrue(TEXT("Already supplied libraries are not duplicated"),
		FClingInterpreterWorker::ResolveLinkLibraries(Imports) == Imports);
	TestTrue(TEXT("No mutation of the file package"), Minimal.Libraries.IsEmpty());
	for (const FString& Library : Imports)
	{
		TestTrue(TEXT("SBP request exposes the same Worker inputs"), Request.Contains(FPaths::GetCleanFilename(Library)));
	}
	File.Modules.Pop();
	TestFalse(TEXT("A missing pin is incompatible"), IsUsable(File, Detail));
	TestTrue(TEXT("Reject partial file inputs before preparation"), SelectDefault(File, Detail) == ESource::Native);
	TestTrue(TEXT("Reject partial file inputs after preparation"), SelectDefault(File, Detail, true) == ESource::Native);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingUnifiedNotebookTest, "UECling.Integration.AdoptedModules",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingUnifiedNotebookTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestUnified")))
	{
		AddInfo(TEXT("Use -UEClingTestUnified with a disposable typed script using UserWidget.h."));
		return true;
	}
	const double Deadline = FPlatformTime::Seconds() + 300.0;
	AddCommand(new FFunctionLatentCommand([this, Deadline]()
	{
		const auto Status = ClingFileScripts::GetStatus();
		if (Status.Phase != TEXT("active"))
		{
			if (FPlatformTime::Seconds() < Deadline && (Status.Phase == TEXT("queued") || Status.Phase == TEXT("building")))
			{
				return false;
			}
			AddError(Status.Message + TEXT(" ") + Status.LogPath);
			return true;
		}
		ClingFileScripts::FNotebookEnvironment Environment;
		if (!TestTrue(TEXT("The adopted environment includes UMG"),
			ClingFileScripts::GetNotebookEnvironment(Environment) && Environment.Modules.ContainsByPredicate(
				[](const FString& Path) { return Path.Contains(TEXT("UEUMG-")); })))
		{
			return true;
		}
		FString Error;
		auto Open = [&]() { return FClingInterpreterSession::Create(EClingInterpreterBackend::ExternalWorker, TEXT("Default"), Error); };
		auto First = Open();
		if (!First.IsValid())
		{
			AddError(Error);
			return true;
		}
		auto Cell = [this, &First](const TCHAR* Source)
		{
			auto Result = First.Process(Source);
			if (!Result.bSuccess)
			{
				AddError(Result.Diagnostics);
			}
			return Result.bSuccess;
		};
		// Import CoreUObject directly before UMG imports it transitively.
		if (!Cell(TEXT("#include \"UObject/Object.h\"\n#include \"Blueprint/UserWidget.h\"\n"
			"template<class T> T ClingDouble(T V) { return V + V; }\n"
			"int ClingBase() { return GetDefault<UUserWidget>()->GetWidgetFromName(NAME_None) == nullptr ? 21 : -1; }\n")) ||
			!Cell(TEXT("int ClingNext() { return ClingDouble(ClingBase()); }\n")))
		{
			return true;
		}
		int64 Value = 0;
		if (!First.EvaluateInteger(TEXT("ClingNext()"), Value, Error))
		{
			AddError(Error);
			return true;
		}
		TestEqual(TEXT("The next cell can call the first cell and a template"), Value, int64(42));
		// A plain C++ type in an incremental cell must use the same Windows imports as a file script.
		if (!Cell(TEXT("#include \"Windows/MinimalWindowsApi.h\"\n"
			"#include \"HAL/CriticalSection.h\"\n"
			"#include \"Misc/ScopeLock.h\"\n"
			"struct FClingNativeBatch {\n"
			"  TArray<int32> Values;\n"
			"  int32 Add(int32 X) {\n"
			"    FCriticalSection Mutex; FScopeLock Lock(&Mutex);\n"
			"    if (Windows::GetCurrentThreadId() == 0) return -1;\n"
			"    Values.Add(ClingDouble(X)); return Values.Last();\n"
			"  }\n"
			"};\n")) ||
			!Cell(TEXT("int ClingNativeResult() { FClingNativeBatch Batch; return Batch.Add(21); }\n")))
		{
			return true;
		}
		int64 Native = 0;
		if (!First.EvaluateInteger(TEXT("ClingNativeResult()"), Native, Error))
		{
			AddError(Error);
			return true;
		}
		TestEqual(TEXT("MinimalWindowsApi and ordinary C++ types across cells"), Native, int64(42));
		AddInfo(FString::Printf(TEXT("Notebook native batch returned %lld"), Native));
		// Compare constants with the Editor's own reflection data. Never touch
		// an instance using an offset that could belong to a different ABI.
		if (!Cell(TEXT("#include \"Engine/Texture2D.h\"\n#include \"Components/StaticMeshComponent.h\"\n"
			"#include \"Components/SkinnedMeshComponent.h\"\n")))
			return true;
		auto CheckMember = [this, &First, &Error](const TCHAR* TypeName, const TCHAR* MemberName)
		{
			const FString Path = FString(TEXT("/Script/Engine.")) + (TypeName + 1);
			UClass* Class = FindObject<UClass>(nullptr, *Path);
			const FProperty* Property = Class ? Class->FindPropertyByName(FName(MemberName)) : nullptr;
			if (!TestNotNull(*Path, Property)) return false;
			int64 Size = 0, Offset = 0;
			if (!First.EvaluateInteger(FString::Printf(TEXT("sizeof(%s)"), TypeName), Size, Error) ||
				!First.EvaluateInteger(FString::Printf(TEXT("__builtin_offsetof(%s, %s)"), TypeName, MemberName), Offset, Error))
			{
				AddError(Error);
				return false;
			}
			const int64 ExpectedSize = Class->GetStructureSize();
			const int64 ExpectedOffset = Property->GetOffset_ForInternal();
			AddInfo(FString::Printf(TEXT("UECling ABI %s.%s size=%lld/%lld offset=%lld/%lld (script/Editor)"),
				TypeName, MemberName, Size, ExpectedSize, Offset, ExpectedOffset));
			return TestEqual(TypeName, Size, ExpectedSize) && TestEqual(MemberName, Offset, ExpectedOffset);
		};
		if (!CheckMember(TEXT("UTexture2D"), TEXT("FirstResourceMemMip")) ||
			!CheckMember(TEXT("UStaticMeshComponent"), TEXT("ForcedLodModel")) ||
			!CheckMember(TEXT("USkinnedMeshComponent"), TEXT("StreamingDistanceMultiplier")))
			return true;
		const auto Scope = First.GetScope(TEXT("UUserWidget"), Error);
		TestTrue(TEXT("UMG scope handle"), Scope.IsValid());
		TestEqual(TEXT("Native type name"), First.GetName(Scope, Error), FString(TEXT("UUserWidget")));
		auto Second = Open();
		if (!Second.IsValid())
		{
			AddError(Error);
			return true;
		}
		TestTrue(TEXT("Distinct Notebook sessions"), First.GetId() != Second.GetId());
		TestTrue(TEXT("A foreign handle must not resolve"), Second.GetName(Scope, Error).IsEmpty() && !Error.IsEmpty());
		int64 Other = 0;
		if (!Second.EvaluateInteger(TEXT("6 * 7"), Other, Error))
		{
			AddError(Error);
		}
		TestEqual(TEXT("The second clone has working code generation"), Other, int64(42));
		AddInfo(FString::Printf(TEXT("Shared environment %s with %d PCMs, Notebook results %lld and %lld"),
			*Environment.Identity, Environment.Modules.Num(), Value, Other));
		return true;
	}));
	return true;
}

#endif
