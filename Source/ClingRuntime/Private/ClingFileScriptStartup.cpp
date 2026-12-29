#include "ClingFileScriptStartup.h"
#include "ClingFileScriptWorkspace.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "ClingFunctionReload.h"
#include "ClingLog/ClingLog.h"
#include "ClingSetting.h"
#include "HAL/PlatformMisc.h"
#include "Containers/StringView.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "Hash/Blake3.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/App.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace ClingFileScripts::Startup
{
namespace
{
FString Receipt()
{
	return FPaths::ProjectIntermediateDir() / TEXT("UECling/FileScripts/LastInstalled.txt");
}

FString ManualProfile()
{
	return FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json");
}

FName DefaultPackage()
{
	return FName(*FString::Printf(TEXT("/Script/%sScripts"), FApp::GetProjectName()));
}

TSharedPtr<FJsonObject> Parse(const FString& Text)
{
	TSharedPtr<FJsonObject> Object;
	return FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Object) ? Object : nullptr;
}

FName ReadPackage(const FJsonObject& Profile)
{
	const TArray<TSharedPtr<FJsonValue>>* Headers = nullptr;
	const TSharedPtr<FJsonObject>* Header = nullptr;
	FString Module;
	if (Profile.TryGetArrayField(TEXT("typed_headers"), Headers) && Headers->Num() == 1 &&
		(*Headers)[0]->TryGetObject(Header) && (*Header)->TryGetStringField(TEXT("module"), Module) &&
		!Module.IsEmpty() && Module.Len() < NAME_SIZE - 9)
	{
		for (TCHAR C : Module)
		{
			if (!FChar::IsAlnum(C) && C != TEXT('_')) return NAME_None;
		}
		return FName(*(TEXT("/Script/") + Module));
	}
	return NAME_None;
}

void Append(FBlake3& Hash, const FString& Value)
{
	const int32 Size = Value.Len() * sizeof(TCHAR);
	Hash.Update(&Size, sizeof(Size));
	Hash.Update(*Value, Size);
}

FString InputsDigest(const FString& Profile, const FString& Result)
{
	FBlake3 Hash;
	Append(Hash, Profile);
	Append(Hash, Result);
	return LexToString(Hash.Finalize());
}

bool Stamp(FBlake3& Hash, const FString& Path)
{
	const FFileStatData Info = IFileManager::Get().GetStatData(*Path);
	if (!Info.bIsValid || Info.bIsDirectory) return false;
	Append(Hash, FPaths::ConvertRelativePathToFull(Path));
	Append(Hash, LexToString(Info.FileSize));
	Append(Hash, LexToString(Info.ModificationTime.GetTicks()));
	return true;
}

// Match NativeUht._registration_config. UE 5.9's UhtConfigImpl does not
// consume these asset paths. Preserve every other byte, including line endings.
void MaskStartupMaps(TArray<uint8>& Bytes)
{
	if (Bytes.IsEmpty() || Bytes.Contains(0)) return;
	const ANSICHAR* Data = reinterpret_cast<const ANSICHAR*>(Bytes.GetData());
	constexpr ANSICHAR Replacement[] = "/UECling/Map";
	TArray<uint8> Filtered;
	int32 KeepFrom = 0;
	bool bMaps = false;
	for (int32 Start = 0; Start < Bytes.Num();)
	{
		int32 End = Start;
		while (End < Bytes.Num() && Data[End] != '\n') ++End;
		FAnsiStringView Line(Data + Start, End - Start);
		if (Line.EndsWith('\r')) Line.RemoveSuffix(1);
		if (End < Bytes.Num() && Line.TrimEnd().EndsWith('\\')) return; // Continuation.
		if (!Start && Line.StartsWith("\xef\xbb\xbf")) Line.RemovePrefix(3);
		Start = End + 1;
		if (Line.TrimStart().StartsWith('['))
		{
			bMaps = Line.Equals("[/Script/EngineSettings.GameMapsSettings]", ESearchCase::CaseSensitive);
			continue;
		}
		int32 Equals;
		if (!bMaps || !Line.FindChar('=', Equals)) continue;
		const FAnsiStringView Key = Line.Left(Equals);
		if (!Key.Equals("EditorStartupMap", ESearchCase::CaseSensitive) &&
			!Key.Equals("GameDefaultMap", ESearchCase::CaseSensitive)) continue;
		const FAnsiStringView Path = Line.RightChop(Equals + 1);
		if (Path.Len() < 2 || !Path.StartsWith('/')) continue;
		bool bSimple = true;
		for (ANSICHAR C : Path)
		{
			if (!((C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z') || (C >= '0' && C <= '9') ||
				C == '_' || C == '.' || C == '/' || C == '-'))
			{
				bSimple = false;
				break;
			}
		}
		if (!bSimple) continue;
		const int32 Offset = int32(Path.GetData() - Data);
		Filtered.Append(Bytes.GetData() + KeepFrom, Offset - KeepFrom);
		Filtered.Append(reinterpret_cast<const uint8*>(Replacement), UE_ARRAY_COUNT(Replacement) - 1);
		KeepFrom = Offset + Path.Len();
	}
	if (KeepFrom)
	{
		Filtered.Append(Bytes.GetData() + KeepFrom, Bytes.Num() - KeepFrom);
		Bytes = MoveTemp(Filtered);
	}
}

bool AddContents(FBlake3& Hash, const FString& Path, bool bProjectEngine = false)
{
	TArray<uint8> Bytes;
	if (!FFileHelper::LoadFileToArray(Bytes, *Path)) return false;
	if (bProjectEngine) MaskStartupMaps(Bytes);
	Append(Hash, FPaths::ConvertRelativePathToFull(Path));
	Append(Hash, LexToString(Bytes.Num()));
	if (!Bytes.IsEmpty()) Hash.Update(Bytes.GetData(), Bytes.Num());
	return true;
}

bool AddModule(FBlake3& Hash, FName Name)
{
	FModuleStatus ModuleStatus;
	return FModuleManager::Get().QueryModule(Name, ModuleStatus) && Stamp(Hash, ModuleStatus.FilePath);
}

// registration_compatibility includes the contents of the driver and the
// actual generator dependencies. Installing an obsolete generation first
// can leave the new class in a session-only package after an offline update.
bool AddRegistrationTools(FBlake3& Hash, const FJsonObject& Result)
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	TArray<FString> Names;
	if (!Plugin || !Result.TryGetStringArrayField(TEXT("registration_tools"), Names) ||
		!Names.Contains(FString(TEXT("BuildIncremental.py")))) return false;
	const FString Root = Plugin->GetBaseDir() / TEXT("Tools/ScriptCompiler");
	for (const FString& Name : Names)
	{
		if (!Name.EndsWith(TEXT(".py")) || Name.Len() <= 3) return false;
		for (const TCHAR C : FStringView(Name).LeftChop(3))
			if (!FChar::IsAlnum(C) && C != TEXT('_')) return false;
		if (!AddContents(Hash, Root / Name)) return false;
	}
	return true;
}

// A receipt is local build state. It is not a portable package or a substitute
// for the Worker's full dependency checks. Never follow a DLL path from a
// loose result.json or select the newest successful compilation by timestamp.
FString HostAndImage(const FJsonObject& Profile, const FJsonObject& Result)
{
	const FName Package = ReadPackage(Profile);
	const TSharedPtr<FJsonObject>* Links = nullptr;
	const TSharedPtr<FJsonObject>* Link = nullptr;
	FString Dll, Cache;
	bool bOk = false;
	if (Package.IsNone() || !Result.TryGetBoolField(TEXT("ok"), bOk) || !bOk ||
		!Result.TryGetObjectField(TEXT("links"), Links) || (*Links)->Values.Num() != 1 ||
		!(*Links)->Values.CreateConstIterator().Value()->TryGetObject(Link) ||
		!(*Link)->TryGetStringField(TEXT("dll"), Dll) || FPaths::IsRelative(Dll) ||
		!FPaths::GetExtension(Dll).Equals(TEXT("dll"), ESearchCase::IgnoreCase) ||
		!Profile.TryGetStringField(TEXT("cache"), Cache))
	{
		return {};
	}
	const FString Project = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	Cache = FPaths::ConvertRelativePathToFull(Project, Cache);
	if (!FPaths::IsUnderDirectory(Dll, Cache)) return {};
	const bool bManual = FPaths::FileExists(ManualProfile());
	FString ProfileFolder = TEXT("Scripts");
	if (Profile.HasField(TEXT("script_root")) && !Profile.TryGetStringField(TEXT("script_root"), ProfileFolder)) return {};
	if (!bManual && (Package != DefaultPackage() || !FPaths::IsSamePath(ProfileFolder, SourceDirectory()) ||
		!FPaths::IsSamePath(Cache, FPaths::ProjectSavedDir() /
			FString::Printf(TEXT("UECling/TypedActions-%sScripts"), FApp::GetProjectName()))))
	{
		return {};
	}

	FBlake3 Hash;
	Append(Hash, Project);
	Append(Hash, FPaths::ConvertRelativePathToFull(FPaths::EngineDir()));
	Append(Hash, FEngineVersion::Current().ToString());
	Append(Hash, bManual ? TEXT("manual") : TEXT("managed"));
	if (!bManual)
	{
		if (!AddRegistrationTools(Hash, Result)) return {};
		// Offline changes to the entry policy must take effect on the first
		// live image. A restored DLL without gates cannot grow them later.
		const UClingSetting* Settings = GetDefault<UClingSetting>();
		Append(Hash, Settings->bReloadScriptFunctions ? TEXT("reload-v1") :
			Settings->bReloadScriptStructMethods ? TEXT("struct-methods-v1") : TEXT("ordinary"));
		Append(Hash, FPlatformMisc::GetEnvironmentVariable(TEXT("UECLING_FUNCTION_RELOAD")));
		const FString MethodSource = FPlatformMisc::GetEnvironmentVariable(TEXT("UECLING_METHOD_SOURCE"));
		if (!MethodSource.IsEmpty())
		{
			Append(Hash, TEXT("method-source-v1"));
			Append(Hash, MethodSource);
		}
		Append(Hash, FPlatformMisc::GetEnvironmentVariable(TEXT("UECLING_SCRIPT_LAYOUT")));
	}
	// An offline config edit affecting UHT needs a fresh initial registration.
	for (const TCHAR* Name : {TEXT("DefaultEngine.ini"), TEXT("DefaultEditor.ini")})
	{
		const FString Ini = FPaths::ProjectConfigDir() / Name;
		if (FPaths::FileExists(Ini) && !AddContents(Hash, Ini, FCString::Strcmp(Name, TEXT("DefaultEngine.ini")) == 0)) return {};
	}
	if (!AddContents(Hash, FPaths::GetProjectFilePath()) || !AddModule(Hash, TEXT("ClingRuntime")) ||
		!AddModule(Hash, TEXT("ClingLoadModule")))
	{
		return {};
	}
	// The target export, UHT manifest, response file and shared definitions
	// belong to the native build. Include any actual native import libraries.
	const TSharedPtr<FJsonObject>* Inputs = nullptr;
	if (Profile.TryGetObjectField(TEXT("target_inputs"), Inputs))
	{
		for (const auto& Input : (*Inputs)->Values)
		{
			if (!Stamp(Hash, FString(Input.Key))) return {};
		}
	}
	const TSharedPtr<FJsonObject>* Environment = nullptr;
	TArray<FString> Libraries;
	if (Result.TryGetObjectField(TEXT("notebook"), Environment) &&
		(*Environment)->TryGetStringArrayField(TEXT("libraries"), Libraries))
	{
		for (const FString& Library : Libraries)
		{
			if (!Stamp(Hash, Library)) return {};
			FString Module = FPaths::GetBaseFilename(Library);
			if (Module.RemoveFromStart(TEXT("UnrealEditor-")) && !AddModule(Hash, FName(*Module))) return {};
		}
	}

	// Installing old layouts first would strand offline header edits in a
	// session-only package. Let the new build own the canonical names instead.
	TArray<FString> Roots;
	Profile.TryGetStringArrayField(TEXT("source_roots"), Roots);
	if (Roots.IsEmpty()) Roots.Add(bManual ? FString(TEXT("Scripts")) : SourceDirectory());
	TArray<FString> Headers;
	for (const FString& Root : Roots)
	{
		const FString Full = FPaths::ConvertRelativePathToFull(Project, Root);
		if (!FPaths::DirectoryExists(Full) || !FPaths::IsUnderDirectory(Full, Project)) return {};
		IFileManager::Get().FindFilesRecursive(Headers, *Full, TEXT("*"), true, false);
	}
	Headers.Sort();
	for (const FString& Header : Headers)
	{
		const FString Extension = FPaths::GetExtension(Header).ToLower();
		if (Extension == TEXT("h") || Extension == TEXT("hpp") || Extension == TEXT("inl"))
		{
			// Source control may preserve both size and modification time.
			if (!AddContents(Hash, Header)) return {};
		}
	}
	if (!AddContents(Hash, Dll)) return {};
	const TSharedPtr<FJsonObject>* Routes = nullptr;
	if (Result.HasField(TEXT("function_reload")))
	{
		int32 Version = 0;
		if (!Result.TryGetObjectField(TEXT("function_reload"), Routes) ||
			!(*Routes)->TryGetNumberField(TEXT("version"), Version) || (Version != 1 && Version != 2)) return {};
		if (Version == 2)
		{
			FString Changes;
			if (!Functions::ReadChangesPath(Result, Dll, Changes) || !AddContents(Hash, Changes)) return {};
		}
	}
	return LexToString(Hash.Finalize());
}
}

bool HasReceipt()
{
	return FPaths::FileExists(Receipt());
}

FName PackageName()
{
	if (!FPaths::FileExists(ManualProfile())) return DefaultPackage();
	FString Text;
	if (FFileHelper::LoadFileToString(Text, *ManualProfile()))
	{
		if (const auto Profile = Parse(Text))
		{
			const FName Name = ReadPackage(*Profile);
			if (!Name.IsNone()) return Name;
		}
	}
	return DefaultPackage();
}

void Remember(const FString& JobId, const FString& Profile, const FString& ResultText, const FJsonObject& Candidate)
{
	const auto Parsed = Parse(Profile);
	if (!Parsed) return;
	const FString Signature = HostAndImage(*Parsed, Candidate);
	if (Signature.IsEmpty()) return;
	// Bind the receipt to the exact text accepted by FinishBuild, even if
	// installation was deferred. Restore checks the disk copy independently.
	const FString File = Receipt();
	const FString Temp = File + TEXT(".") + JobId + TEXT(".tmp");
	const FString Text = TEXT("1\n") + JobId + TEXT("\n") + InputsDigest(Profile, ResultText) + TEXT("\n") + Signature;
	if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(File), true) ||
		!FFileHelper::SaveStringToFile(Text, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM) ||
		!IFileManager::Get().Move(*File, *Temp, true, false, false, true))
	{
		IFileManager::Get().Delete(*Temp);
		UE_LOG(LogCling, Warning, TEXT("file_script startup=receipt_write_failed"));
	}
}

TSharedPtr<FJsonObject> Restore(const FString& JobRoot, FString& Profile)
{
	FString Text;
	if (!FFileHelper::LoadFileToString(Text, *Receipt())) return {};
	TArray<FString> Parts;
	Text.ParseIntoArrayLines(Parts, false);
	FGuid Id;
	if (Parts.Num() != 4 || Parts[0] != TEXT("1") || !FGuid::ParseExact(Parts[1], EGuidFormats::Digits, Id) ||
		Parts[2].Len() != 64 || Parts[3].Len() != 64) return {};
	const FString Directory = JobRoot / Id.ToString(EGuidFormats::Digits);
	FString Result, Manual;
	if (!FFileHelper::LoadFileToString(Profile, *(Directory / TEXT("profile.json"))) ||
		!FFileHelper::LoadFileToString(Result, *(Directory / TEXT("result.json"))) ||
		InputsDigest(Profile, Result) != Parts[2] || (FPaths::FileExists(ManualProfile()) &&
			(!FFileHelper::LoadFileToString(Manual, *ManualProfile()) || Manual != Profile))) return {};
	const auto Parsed = Parse(Profile);
	const auto Candidate = Parse(Result);
	FString JobId;
	if (!Parsed || !Candidate || !Candidate->TryGetStringField(TEXT("job"), JobId) || JobId != Parts[1] ||
		HostAndImage(*Parsed, *Candidate) != Parts[3]) return {};
	return Candidate;
}
}
#endif
