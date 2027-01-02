#include "ClingScriptArtifact.h"
#include "ClingScriptCompileOptions.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "ClingInterpreterWorker.h"
#include "ClingMethodSignature.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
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

// Every image is already resident for the lifetime of this Editor. Only two
// revisions per slot are indexed. No UObject or compiler context is retained.
struct FClingScriptVersion
{
	struct FImage
	{
		FString Key, Proof, Session;
		void* Handle = nullptr;
	};
	struct FSlot
	{
		FString Body;
		TSharedPtr<const FImage> Image;
	};
	FString Context;
	TMap<FString, FSlot> Active, Previous;
	// Class construction is shared by all slots. Keep its proof even after
	// every method in the original image has been replaced.
	TSharedPtr<const FImage> ClassImage;
};

FString FClingScriptEdit::FPart::BodyKey(const FString& Source) const
{
	FBlake3 Hash;
	ClingScriptArtifact::Append(Hash, Source.Mid(Begin, End - Begin));
	return LexToString(Hash.Finalize());
}

// This is only a clone-size hint. The real plan still verifies the complete
// context and every input in the selected images before any code can run.
bool FClingScriptEdit::MayNeedCompiler(const FString& Source) const
{
	if (!Base) return true;
	for (const auto& Part : Parts)
	{
		const FString Body = Part.BodyKey(Source);
		const auto* Current = Base->Active.Find(Part.Symbol);
		if (Current && Current->Body == Body) continue;
		const auto* Prior = Base->Previous.Find(Part.Symbol);
		if (!Prior || Prior->Body != Body) return true;
	}
	return false;
}

FString FClingScriptEdit::Project(const FString& Source, const FString& Keep, bool bDropExports, bool bReuseConstructor) const
{
	FString Code = Source;
	// All exports come after all method definitions. Process both blocks
	// backwards so offsets always refer to the original string.
	if (bDropExports)
	{
		if (bReuseConstructor)
			Code.RemoveAt(ConstructorBegin, ConstructorEnd - ConstructorBegin, EAllowShrinking::No);
		for (int32 I = Parts.Num() - 1; I >= 0; --I)
		{
			const auto& P = Parts[I];
			if (P.Symbol != Keep) Code.RemoveAt(P.ExportBegin, P.ExportEnd - P.ExportBegin, EAllowShrinking::No);
		}
	}
	for (int32 I = Parts.Num() - 1; I >= 0; --I)
	{
		const auto& P = Parts[I];
		if (P.Symbol == Keep) continue;
		Code.RemoveAt(P.Begin, P.End - P.Begin, EAllowShrinking::No);
		Code.InsertAt(P.Begin, TEXT(";\n"));
	}
	return Code;
}

TSharedPtr<FClingScriptArtifact> FClingScriptArtifact::Create(const FClingMethodSource& Source,
	const FString& Environment, const TArray<FString>& Arguments, const FString& AllocationLibrary)
{
	using namespace ClingScriptArtifact;
	if (Environment.IsEmpty() || Source.CacheOwner.IsEmpty() || Source.Code.IsEmpty() ||
		FParse::Param(FCommandLine::Get(), TEXT("UEClingNoScriptDLLCache")) ||
		FParse::Param(FCommandLine::Get(), TEXT("UEClingNotebookFrontendTrace"))) return {};

	auto MakeKey = [&](const FString& Code) -> FString
	{
		FBlake3 Hash;
		Append(Hash, TEXT("UECling.SBP.DLL.1"));
		Append(Hash, FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()));
		Append(Hash, FEngineVersion::Current().ToString());
		Append(Hash, Source.CacheOwner);
		Append(Hash, Code);
		Append(Hash, Environment);
		for (const FString& Arg : Arguments) Append(Hash, Arg);
		const FString Worker = FindClingCompilerWorker();
		if (!Tool(Hash, Worker) || !Tool(Hash, FPaths::GetPath(Worker) / TEXT("clangCppInterOp.dll")) ||
			!Tool(Hash, FModuleManager::Get().GetModuleFilename(TEXT("ClingRuntime"))) ||
			(!AllocationLibrary.IsEmpty() && !Tool(Hash, AllocationLibrary))) return {};
		return LexToString(Hash.Finalize());
	};
	auto Result = MakeShared<FClingScriptArtifact>();
	Result->Owner = Source.CacheOwner;
	Result->Key = MakeKey(Source.Code);
	if (Result->Key.IsEmpty()) return {};
	if (Source.Edit && (Source.Edit->Parts.Num() > 1 ||
		(Source.Edit->Parts.Num() == 1 && FClingScriptCompileOptions::Get().bPreloadModules)) &&
		!FParse::Param(FCommandLine::Get(), TEXT("UEClingNoScriptMethodReuse")))
	{
		Result->Edit = Source.Edit;
		Result->Draft = MakeShared<FClingScriptVersion>();
		Result->Draft->Context = MakeKey(Source.Edit->Project(Source.Code, {}, false));
		for (const auto& P : Source.Edit->Parts)
		{
			Result->Draft->Active.Add(P.Symbol).Body = P.BodyKey(Source.Code);
		}
	}
	Result->bRestore = Source.bRestoreAccepted;
	Result->Receipt = FPaths::ConvertRelativePathToFull(FPaths::ProjectIntermediateDir()) /
		TEXT("UECling/ScriptBlueprint/Compiled") / (Result->Key + TEXT(".txt"));
	return Result;
}

void FClingScriptArtifact::DescribeEdit(const TSharedRef<FJsonObject>& Request) const
{
	const auto& Options = FClingScriptCompileOptions::Get();
	if (bEditProtocol && Options.bPreloadModules && Draft && !Draft->Context.IsEmpty() && !bRestore)
	{
		// Context hashes the complete generated source without method bodies,
		// including the owner, toolchain, arguments and environment identity.
		Request->SetStringField(TEXT("script_context"), Draft->Context);
		// A verified one-method edit may use the warm prefix even though
		// its output is a complete, independently restorable DLL.
		Request->SetBoolField(TEXT("script_delta"), Expected.IsValid());
		if (Options.bPrewarmTemplates)
			Request->SetBoolField(TEXT("script_template_warm"), true);
	}
}

bool FClingScriptArtifact::Plan(const FString& Source, const TSharedRef<FJsonObject>& Check)
{
	if (!Edit || !Edit->Base || bRestore || !Draft || Draft->Context.IsEmpty() ||
		Draft->Context != Edit->Base->Context) return false;
	const auto& Base = *Edit->Base;
	const bool bSingle = Edit->Parts.Num() == 1;
	if (bSingle && (!bEditProtocol || !Base.ClassImage)) return false;
	TArray<TSharedPtr<const FClingScriptVersion::FImage>> Images;
	for (auto& Pair : Draft->Active)
	{
		const auto* Current = Base.Active.Find(Pair.Key);
		if (!Current || !Current->Image) return false;
		const auto* Prior = Base.Previous.Find(Pair.Key);
		if (Current->Body == Pair.Value.Body)
		{
			Pair.Value.Image = Current->Image;
			if (Prior) Draft->Previous.Add(Pair.Key, *Prior);
		}
		else
		{
			Draft->Previous.Add(Pair.Key, *Current);
			if (Prior && Prior->Body == Pair.Value.Body) Pair.Value.Image = Prior->Image;
			else
			{
				if (!Changed.IsEmpty()) return false;
				Changed = Pair.Key;
				continue;
			}
		}
		Images.AddUnique(Pair.Value.Image);
	}
	if (bSingle)
	{
		// There is no other method to retain. Verify the full image that
		// will actually run on undo, or the previous inputs for a fresh edit.
		// Always keep the constructor in newly built single-method images.
		if (Changed.IsEmpty())
		{
			if (Images.Num() != 1 || !Images[0]) return false;
			Draft->ClassImage = Images[0];
		}
		else Images.Add(Base.ClassImage);
	}
	// Only an already accepted full image can supply a shared constructor.
	// Its inputs must pass the same check as every method, including on rollback.
	else if (Base.ClassImage && Edit->ConstructorBegin >= 0 && Edit->ConstructorEnd > Edit->ConstructorBegin &&
		Edit->ConstructorEnd <= Source.Len() && bEditProtocol && FClingScriptCompileOptions::Get().bReuseConstructor)
	{
		Draft->ClassImage = Base.ClassImage;
		Images.AddUnique(Draft->ClassImage);
	}
	if (Images.IsEmpty() || Images.Num() > 8) return false; // Worker proof batch limit
	TArray<TSharedPtr<FJsonValue>> Members;
	for (const auto& Image : Images)
	{
		const auto Item = Images.Num() == 1 ? Check : MakeShared<FJsonObject>();
		Item->SetStringField(TEXT("previous"), Image->Session);
		Item->SetStringField(TEXT("script_key"), Image->Key);
		Item->SetStringField(TEXT("script_proof"), Image->Proof);
		if (Images.Num() > 1) Members.Add(MakeShared<FJsonValueObject>(Item));
	}
	if (!Members.IsEmpty()) Check->SetArrayField(TEXT("members"), MoveTemp(Members));
	if (!bSingle && !Changed.IsEmpty()) Delta = Edit->Project(Source, Changed, true, Draft->ClassImage.IsValid());
	return true;
}

void FClingScriptArtifact::AcceptPlan(const TSharedRef<FJsonObject>& Request, void*& Existing)
{
	bPartial = Edit->Parts.Num() > 1;
	Expected = Edit->Base;
	if (Changed.IsEmpty())
	{
		Version = Draft;
		Existing = Draft->Active.CreateConstIterator().Value().Image->Handle;
	}
	else if (bPartial)
	{
		FBlake3 Fragment;
		ClingScriptArtifact::Append(Fragment, TEXT("UECling.SBP.Method.1"));
		ClingScriptArtifact::Append(Fragment, Draft->Context);
		ClingScriptArtifact::Append(Fragment, Delta);
		Key = LexToString(Fragment.Finalize());
		Request->SetStringField(TEXT("code"), Delta);
	}
	UE_LOG(LogTemp, Display, TEXT("UECling SBP methods asset=%s compiled=%d reused=%d changed=%s constructor_reused=%d"),
		*Owner, Changed.IsEmpty() ? 0 : 1, Draft->Active.Num() - (Changed.IsEmpty() ? 0 : 1), *Changed, Draft->ClassImage.IsValid());
}

bool FClingScriptArtifact::ReusesConstructor() const
{
	return bPartial && Draft && Draft->ClassImage;
}

void* FClingScriptArtifact::MethodImage(const TCHAR* Symbol) const
{
	if (!bPartial || !Draft) return nullptr;
	if (Draft->ClassImage && FCString::Strcmp(Symbol, TEXT("UEClingConstruct_V1")) == 0)
		return Draft->ClassImage->Handle;
	const auto* Slot = Draft->Active.Find(Symbol);
	return Slot && Slot->Image ? Slot->Image->Handle : nullptr;
}

bool FClingScriptArtifact::MatchesConstructor(const TArray<uint32>& ClassLayout, const TArray<uint32>& MethodLayout) const
{
	if (!ReusesConstructor()) return true;
	// Keep fresh layout queries in every delta. Compare the complete layout
	// (including inherited fields and call frame) before publishing the binding.
	auto Matches = [&](const TCHAR* Symbol, const TArray<uint32>& Layout)
	{
		using FQuery = void (*)(uint32*);
		const auto Query = reinterpret_cast<FQuery>(FPlatformProcess::GetDllExport(Draft->ClassImage->Handle, Symbol));
		if (!Query) return false;
		TArray<uint32> Original;
		Original.SetNumZeroed(Layout.Num());
		Query(Original.GetData());
		return Original == Layout;
	};
	return Matches(TEXT("UEClingClassLayout_V1"), ClassLayout) && Matches(TEXT("UEClingMethodLayout_V4"), MethodLayout);
}

void FClingScriptArtifact::Capture(const FString& Proof, const FString& Session, void* Handle)
{
	if (!Draft || !Handle || Draft->Context.IsEmpty() || !ObjectKey.IsEmpty()) return;
	auto Image = MakeShared<FClingScriptVersion::FImage>();
	Image->Session = Session;
	Image->Key = Key;
	Image->Proof = Proof;
	Image->Handle = Handle;
	if (!bPartial)
	{
		// Keep one verified revision for single-method rollback. A failed
		// plan may have populated Previous before a mismatch was detected.
		if (!Expected) Draft->Previous.Reset();
		Draft->ClassImage = Image;
	}
	for (auto& Pair : Draft->Active)
		if (!bPartial || Pair.Key == Changed) Pair.Value.Image = Image;
	Version = Draft;
}

void FClingScriptArtifact::JoinGroup(const FString& Group)
{
	// A grouped image has prefixed exports, never mix with standalone images.
	Edit.Reset();
	Draft.Reset();
	// A scoped object belongs only to its script. A DLL belongs to an
	// exact sorted group. Neither can use a standalone script's receipt.
	const FString Root = FPaths::GetPath(Receipt);
	FBlake3 Unit;
	ClingScriptArtifact::Append(Unit, TEXT("UECling.SBP.ScopedUnit.1"));
	ClingScriptArtifact::Append(Unit, Key);
	ObjectKey = LexToString(Unit.Finalize());
	ObjectReceipt = Root / TEXT("Objects") / (ObjectKey + TEXT(".txt"));

	FBlake3 Hash;
	ClingScriptArtifact::Append(Hash, TEXT("UECling.SBP.Group.2"));
	ClingScriptArtifact::Append(Hash, Group);
	ClingScriptArtifact::Append(Hash, ObjectKey);
	Key = LexToString(Hash.Finalize());
	Receipt = Root / TEXT("Groups") / (Key + TEXT(".txt"));
}

static bool ValidSession(const FString& Text, FGuid& Session)
{
	return FGuid::ParseExact(Text, EGuidFormats::Digits, Session) && Session.IsValid() &&
		Text.Equals(Session.ToString(EGuidFormats::Digits), ESearchCase::CaseSensitive);
}

static FString CellPath(const FString& Session, const TCHAR* Extension)
{
	return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir()) / TEXT("UECling/NotebookSessions") /
		Session / (Session + TEXT("-Cell1.") + Extension);
}

bool FClingScriptArtifact::Read(const TSharedRef<FJsonObject>& Request, FString& Dll) const
{
	return ReadTicket(Request, Dll, nullptr);
}

bool FClingScriptArtifact::ReadObject(const TSharedRef<FJsonObject>& Request, FString& Object, FGuid& Session) const
{
	return !ObjectKey.IsEmpty() && ReadTicket(Request, Object, &Session);
}

bool FClingScriptArtifact::ReadTicket(const TSharedRef<FJsonObject>& Request, FString& File, FGuid* ObjectSession) const
{
	using namespace ClingScriptArtifact;
	const bool bSharedImage = !ObjectSession && !ObjectKey.IsEmpty();
	const FString& Ticket = ObjectSession ? ObjectReceipt : Receipt;
	const int64 Size = IFileManager::Get().FileSize(*Ticket);
	if (!bRestore || Size <= 0 || Size > 512) return false;
	FString Text;
	TArray<FString> Parts;
	FGuid Session;
	if (!FFileHelper::LoadFileToString(Text, *Ticket) ||
		Text.ParseIntoArray(Parts, TEXT("|"), false) != (bSharedImage ? 5 : 4) ||
		!Parts[0].Equals(ObjectSession ? ObjectKey : Key, ESearchCase::CaseSensitive) ||
		!ValidSession(Parts[1], Session) || !IsHash(Parts[2]) || !IsHash(Parts[3])) return false;

	// Never accept a path from an asset or receipt. After a partial rebuild
	// a member's proof may belong to an earlier session than its new DLL.
	FGuid Image;
	if (bSharedImage && !ValidSession(Parts[4], Image)) return false;
	const FString Path = CellPath(bSharedImage ? Parts[4] : Parts[1], ObjectSession ? TEXT("obj") : TEXT("dll"));
	if (bSharedImage && !File.IsEmpty() && !FPaths::IsSamePath(File, Path)) return false;
	if (FileDigest(Path) != Parts[3]) return false;
	File = Path;
	if (ObjectSession) *ObjectSession = Session;
	Request->SetStringField(TEXT("previous"), Parts[1]);
	Request->SetStringField(TEXT("script_key"), InputKey());
	Request->SetStringField(TEXT("script_proof"), Parts[2]);
	return true;
}

bool FClingScriptArtifact::Reserve(const FString& Dll)
{
	return ReserveImages(MakeArrayView(&Dll, 1));
}

bool FClingScriptArtifact::ReserveImages(TConstArrayView<FString> Images)
{
	// Modules remain loaded for escaped delegates. Never re-run static
	// initialization on one of those images, even if an asset is unloaded.
	static FCriticalSection Mutex;
	static TSet<FString> Loaded;
	FScopeLock Lock(&Mutex);
	// Reserve the whole set or none of it. A conflict in the last unit
	// must not consume the first unit's otherwise usable receipt.
	TSet<FString> Names;
	for (const FString& Dll : Images)
	{
		FString Name = FPaths::GetCleanFilename(Dll);
		if (Name.IsEmpty() || Names.Contains(Name) || Loaded.Contains(Name)) return false;
		Names.Add(MoveTemp(Name));
	}
	Loaded.Append(Names);
	return !Names.IsEmpty();
}

void FClingScriptArtifact::Record(const TSharedPtr<FJsonObject>& Fields, const FString& Dll, const FGuid& Session, void* Handle)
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
	Capture(Proof, Session.ToString(EGuidFormats::Digits), Handle);
	if (bPartial) return; // Never publish a single method as a full asset DLL.
	const FString Hash = ClingScriptArtifact::FileDigest(Dll);
	if (Hash.IsEmpty()) return;
	const FString Id = Session.ToString(EGuidFormats::Digits);
	const FString Evidence = TEXT("|") + Id + TEXT("|") + Proof + TEXT("|");
	if (!ObjectKey.IsEmpty())
	{
		const FString Image = FPaths::GetCleanFilename(FPaths::GetPath(Dll));
		FGuid GroupId;
		if (!ValidSession(Image, GroupId) || !FPaths::IsSamePath(Dll, CellPath(Image, TEXT("dll")))) return;
		Pending = Key + Evidence + Hash + TEXT("|") + Image;
		// A reused object already owns a validated receipt. Only new
		// compilations have capture metadata and need a new object receipt.
		if (!Fields->HasField(TEXT("previous")))
		{
			const FString ObjHash = ClingScriptArtifact::FileDigest(CellPath(Id, TEXT("obj")));
			if (!ObjHash.IsEmpty()) PendingObject = ObjectKey + Evidence + ObjHash;
		}
	}
	else Pending = Key + Evidence + Hash;
	UE_LOG(LogTemp, Display, TEXT("UECling SBP DLL staged asset=%s inputs=%d capture_ms=%.2f"), *Owner, Count, Ms);
}

static bool SaveScriptReceipt(const FString& Receipt, const FString& Data)
{
	auto& Files = IFileManager::Get();
	if (!Files.MakeDirectory(*FPaths::GetPath(Receipt), true)) return false;
	const FString Temp = Receipt + TEXT(".") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	if (FFileHelper::SaveStringToFile(Data, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM) &&
		Files.Move(*Receipt, *Temp, true, false, false, true)) return true;
	Files.Delete(*Temp);
	return false;
}

void FClingScriptArtifact::Publish(const FString& Asset)
{
	if (Pending.IsEmpty() || !Asset.Equals(Owner, ESearchCase::CaseSensitive)) return;
	if (!PendingObject.IsEmpty() && !SaveScriptReceipt(ObjectReceipt, PendingObject))
		UE_LOG(LogTemp, Display, TEXT("UECling SBP could not save scoped object receipt for %s"), *Owner);
	if (SaveScriptReceipt(Receipt, Pending))
	{
		UE_LOG(LogTemp, Display, TEXT("UECling SBP DLL published asset=%s key=%s"), *Owner, *Key);
	}
	else
	{
		UE_LOG(LogTemp, Display, TEXT("UECling SBP DLL could not save receipt for %s"), *Owner);
	}
}

void FClingScriptArtifact::Invalidate() const
{
	if (!bPartial) IFileManager::Get().Delete(*Receipt);
}
#endif
