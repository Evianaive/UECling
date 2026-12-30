#include "ClingScriptArtifact.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "ClingInterpreterWorker.h"
#include "ClingMethodSignature.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "Hash/Blake3.h"
#include "Misc/CommandLine.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Modules/ModuleManager.h"

namespace ClingScriptArtifact
{
static bool IsHash(const FString& Value)
{
	if (Value.Len() != 64) return false;
	for (TCHAR C : Value)
		if (!FChar::IsHexDigit(C)) return false;
	return true;
}

static void Append(FBlake3& Hash, const FString& Value)
{
	const int32 Bytes = Value.Len() * sizeof(TCHAR);
	Hash.Update(&Bytes, sizeof(Bytes));
	Hash.Update(*Value, Bytes);
}

static FString FileDigest(const FString& Path)
{
	TUniquePtr<FArchive> File(IFileManager::Get().CreateFileReader(*Path));
	if (!File || File->TotalSize() <= 0) return {};
	FBlake3 Hash;
	TArray<uint8> Buffer;
	Buffer.SetNumUninitialized(256 * 1024);
	for (int64 Left = File->TotalSize(); Left > 0;)
	{
		const int64 Bytes = FMath::Min<int64>(Buffer.Num(), Left);
		File->Serialize(Buffer.GetData(), Bytes);
		if (File->IsError()) return {};
		Hash.Update(Buffer.GetData(), Bytes);
		Left -= Bytes;
	}
	return LexToString(Hash.Finalize());
}

// Avoid hashing the same installed SDK for every edit. Across Editor
// processes this table starts empty. Rehash the DLL being restored every time.
static bool Tool(FBlake3& Hash, const FString& Path)
{
	const FFileStatData Info = IFileManager::Get().GetStatData(*Path);
	if (!Info.bIsValid || Info.bIsDirectory) return false;
	const FString Stamp = FPaths::ConvertRelativePathToFull(Path) + TEXT("|") + LexToString(Info.FileSize) +
		TEXT("|") + LexToString(Info.ModificationTime.GetTicks());
	static FCriticalSection Mutex;
	static TMap<FString, FString> Digests;
	FScopeLock Lock(&Mutex);
	FString& Value = Digests.FindOrAdd(Stamp);
	if (Value.IsEmpty()) Value = FileDigest(Path);
	if (Value.IsEmpty()) return false;
	Append(Hash, Stamp);
	Append(Hash, Value);
	return true;
}
}

TSharedPtr<FClingScriptArtifact> FClingScriptArtifact::Create(const FClingMethodSource& Source,
	const FString& Environment, const TArray<FString>& Arguments, const FString& AllocationLibrary)
{
	using namespace ClingScriptArtifact;
	if (Environment.IsEmpty() || Source.CacheOwner.IsEmpty() || Source.Code.IsEmpty() ||
		FParse::Param(FCommandLine::Get(), TEXT("UEClingNoScriptDLLCache")) ||
		FParse::Param(FCommandLine::Get(), TEXT("UEClingNotebookFrontendTrace"))) return {};

	FBlake3 Hash;
	Append(Hash, TEXT("UECling.SBP.DLL.1"));
	Append(Hash, FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()));
	Append(Hash, FEngineVersion::Current().ToString());
	Append(Hash, Source.CacheOwner);
	Append(Hash, Source.Code);
	Append(Hash, Environment);
	for (const FString& Arg : Arguments) Append(Hash, Arg);
	const FString Worker = FindClingCompilerWorker();
	if (!Tool(Hash, Worker) || !Tool(Hash, FPaths::GetPath(Worker) / TEXT("clangCppInterOp.dll")) ||
		!Tool(Hash, FModuleManager::Get().GetModuleFilename(TEXT("ClingRuntime"))) ||
		(!AllocationLibrary.IsEmpty() && !Tool(Hash, AllocationLibrary))) return {};

	auto Result = MakeShared<FClingScriptArtifact>();
	Result->Owner = Source.CacheOwner;
	Result->Key = LexToString(Hash.Finalize());
	Result->bRestore = Source.bRestoreAccepted;
	Result->Receipt = FPaths::ConvertRelativePathToFull(FPaths::ProjectIntermediateDir()) /
		TEXT("UECling/ScriptBlueprint/Compiled") / (Result->Key + TEXT(".txt"));
	return Result;
}

void FClingScriptArtifact::JoinGroup(const FString& Group)
{
	// A group hit requires receipts for this exact set, in the same order,
	// all bound to the same image. Never pick up a lone script's receipt.
	bGroup = true;
	FBlake3 Hash;
	ClingScriptArtifact::Append(Hash, TEXT("UECling.SBP.Group.1"));
	ClingScriptArtifact::Append(Hash, Group);
	ClingScriptArtifact::Append(Hash, Key);
	Key = LexToString(Hash.Finalize());
	Receipt = FPaths::GetPath(Receipt) / TEXT("Groups") / (Key + TEXT(".txt"));
}

bool FClingScriptArtifact::Read(const TSharedRef<FJsonObject>& Request, FString& Dll) const
{
	using namespace ClingScriptArtifact;
	const int64 Size = IFileManager::Get().FileSize(*Receipt);
	if (!bRestore || Size <= 0 || Size > 512) return false;
	FString Text;
	TArray<FString> Parts;
	FGuid Session;
	if (!FFileHelper::LoadFileToString(Text, *Receipt) || Text.ParseIntoArray(Parts, TEXT("|"), false) != 4 ||
		Parts[0] != Key || !FGuid::ParseExact(Parts[1], EGuidFormats::Digits, Session) ||
		Parts[1] != Session.ToString(EGuidFormats::Digits) || !IsHash(Parts[2]) || !IsHash(Parts[3])) return false;

	// Never accept an executable path from an asset, source file or receipt.
	// For a group, the first unit owns the DLL. Each remaining unit has
	// its own input manifest and a digest of that same DLL.
	if (!bGroup || Dll.IsEmpty())
		Dll = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir()) / TEXT("UECling/NotebookSessions") /
			Parts[1] / (Parts[1] + TEXT("-Cell1.dll"));
	if (FileDigest(Dll) != Parts[3]) return false;
	Request->SetStringField(TEXT("previous"), Parts[1]);
	Request->SetStringField(TEXT("script_key"), Key);
	Request->SetStringField(TEXT("script_proof"), Parts[2]);
	return true;
}

bool FClingScriptArtifact::Reserve(const FString& Dll)
{
	// Modules remain loaded for escaped delegates. Never re-run static
	// initialization on one of those images, even if an asset is unloaded.
	static FCriticalSection Mutex;
	static TSet<FString> Loaded;
	FScopeLock Lock(&Mutex);
	bool bExists = false;
	Loaded.Add(FPaths::GetCleanFilename(Dll), &bExists);
	return !bExists;
}

void FClingScriptArtifact::Record(const TSharedPtr<FJsonObject>& Fields, const FString& Dll, const FGuid& Session)
{
	FString Proof, Why;
	int32 Count = 0;
	double Ms = 0.;
	Fields->TryGetNumberField(TEXT("capture_ms"), Ms);
	Fields->TryGetNumberField(TEXT("input_count"), Count);
	if (!Fields->TryGetStringField(TEXT("script_proof"), Proof) || !ClingScriptArtifact::IsHash(Proof))
	{
		Fields->TryGetStringField(TEXT("script_skip"), Why);
		UE_LOG(LogTemp, Display, TEXT("UECling SBP DLL skip asset=%s reason=%s inputs=%d"), *Owner,
			Why.IsEmpty() ? TEXT("no-proof") : *Why, Count);
		return;
	}
	const FString Hash = ClingScriptArtifact::FileDigest(Dll);
	if (Hash.IsEmpty()) return;
	Pending = Key + TEXT("|") + Session.ToString(EGuidFormats::Digits) + TEXT("|") + Proof + TEXT("|") + Hash;
	UE_LOG(LogTemp, Display, TEXT("UECling SBP DLL staged asset=%s inputs=%d capture_ms=%.2f"), *Owner, Count, Ms);
}

void FClingScriptArtifact::Publish(const FString& Asset)
{
	if (Pending.IsEmpty() || Asset != Owner) return;
	auto& Files = IFileManager::Get();
	if (!Files.MakeDirectory(*FPaths::GetPath(Receipt), true)) return;
	const FString Temp = Receipt + TEXT(".") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	if (FFileHelper::SaveStringToFile(Pending, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM) &&
		Files.Move(*Receipt, *Temp, true, false, false, true))
	{
		UE_LOG(LogTemp, Display, TEXT("UECling SBP DLL published asset=%s key=%s"), *Owner, *Key);
	}
	else
	{
		Files.Delete(*Temp);
		UE_LOG(LogTemp, Display, TEXT("UECling SBP DLL could not save receipt for %s"), *Owner);
	}
}

void FClingScriptArtifact::Invalidate() const
{
	IFileManager::Get().Delete(*Receipt);
}
#endif
