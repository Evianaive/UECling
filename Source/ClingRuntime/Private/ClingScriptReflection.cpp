#include "ClingScriptReflection.h"
#include "ClingFunctionReload.h"

#include "CoreGlobals.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "UObject/Class.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#if WITH_EDITOR && PLATFORM_WINDOWS
#include "ClingLog/ClingLog.h"
#endif

namespace ClingFileScripts
{
namespace
{
FReflection Latest;

FString ActualPath(const FReflection& Types, const FString& DeclaredPath)
{
	int32 Dot;
	if (Types.SessionPackage.IsEmpty() || !DeclaredPath.FindLastChar(TEXT('.'), Dot))
	{
		return DeclaredPath;
	}
	return Types.SessionPackage + DeclaredPath.Mid(Dot);
}

template <class T>
T* ResolveDefinition(const FString& DeclaredPath, const TArray<FSourceClass>& Entries)
{
	check(IsInGameThread());
	if (Entries.ContainsByPredicate([&](const FSourceClass& E) { return E.ClassPath == DeclaredPath; }))
	{
		return FindObjectSafe<T>(nullptr, *ActualPath(Latest, DeclaredPath));
	}
	return nullptr;
}
}

const FReflection& GetLatestReflection()
{
	check(IsInGameThread());
	return Latest;
}

UClass* FindLatestClass(const FString& DeclaredPath)
{
	return ResolveDefinition<UClass>(DeclaredPath, Latest.Classes);
}

UScriptStruct* FindLatestStruct(const FString& DeclaredPath)
{
	return ResolveDefinition<UScriptStruct>(DeclaredPath, Latest.Structs);
}

FSimpleMulticastDelegate& OnReflectionChanged()
{
	static FSimpleMulticastDelegate Changed;
	return Changed;
}

#if WITH_EDITOR && PLATFORM_WINDOWS
namespace Reflection
{
bool Validate(const FReflection& Definitions)
{
	if (Definitions.Classes.IsEmpty() && Definitions.Structs.IsEmpty())
	{
		return false;
	}
	for (const FSourceClass& Entry : Definitions.Classes)
	{
		const UClass* Type = FindObjectSafe<UClass>(nullptr, *ActualPath(Definitions, Entry.ClassPath));
		if (!Type || !Type->HasAllClassFlags(CLASS_Native | CLASS_Constructed) ||
			Type->HasAnyClassFlags(CLASS_NewerVersionExists))
		{
			return false;
		}
	}
	for (const FSourceClass& Entry : Definitions.Structs)
	{
		const UScriptStruct* Type = FindObjectSafe<UScriptStruct>(nullptr, *ActualPath(Definitions, Entry.ClassPath));
		if (!Type || !(Type->StructFlags & STRUCT_Native) || (Type->StructFlags & STRUCT_NewerVersionExists) ||
			!Type->GetCppStructOps() || Type->GetCppStructOps()->GetSize() != Type->GetStructureSize())
		{
			return false;
		}
	}
	return true;
}

void Publish(FReflection&& Definitions)
{
	check(IsInGameThread());
	const bool bChanged = Latest.Generation != Definitions.Generation || Latest.SessionPackage != Definitions.SessionPackage;
	Latest = MoveTemp(Definitions);
	if (bChanged)
	{
		UE_LOG(LogCling, Display, TEXT("file_script reflection=%s generation=%s classes=%d structs=%d"),
			Latest.SessionPackage.IsEmpty() ? TEXT("canonical") : *Latest.SessionPackage,
			*Latest.Generation, Latest.Classes.Num(), Latest.Structs.Num());
		OnReflectionChanged().Broadcast();
	}
}

bool InstallSession(const FString& Dll, FReflection Definitions, FString& Detail, const FJsonObject* Result)
{
	// Reuse a session graph when only a live instance or a Blueprint still
	// prevents migration. Never bind the cached canonical DLL to this graph.
	static TMap<FString, FString> Packages;
	static TArray<void*> Pinned;
	check(IsInGameThread());
	if (const FString* Existing = Packages.Find(Definitions.Generation))
	{
		Definitions.SessionPackage = *Existing;
		if (!Validate(Definitions))
		{
			Detail = TEXT("The previously registered session types are no longer valid.");
			return false;
		}
	}
	else
	{
		const FString Id = FGuid::NewGuid().ToString(EGuidFormats::Digits).ToLower();
		Definitions.SessionPackage = TEXT("/Script/UEClingSession_") + Id;
		const FString Copy = FPaths::GetPath(Dll) / (TEXT("Session-") + Id + TEXT(".dll"));
		// A DLL owns a single set of static registration records. Give this
		// package a separate image so a same-content retry can still install
		// at the canonical path. The editor never unmaps registered code.
		if (IFileManager::Get().Copy(*Copy, *Dll, false) != COPY_OK)
		{
			Detail = TEXT("Cannot create a separate session DLL next to the build output.");
			return false;
		}
		void* Handle = FPlatformProcess::GetDllHandle(*Copy);
		using FSelect = bool (*)(const TCHAR*);
		using FInstall = UClass* (*)();
		using FInstallStructs = bool (*)();
		const FSelect Select = Handle ? reinterpret_cast<FSelect>(
			FPlatformProcess::GetDllExport(Handle, TEXT("UEClingSelectSessionPackage"))) : nullptr;
		const FInstall Install = Handle ? reinterpret_cast<FInstall>(
			FPlatformProcess::GetDllExport(Handle, TEXT("UEClingInstallTypedScript"))) : nullptr;
		const FInstallStructs InstallStructs = Handle ? reinterpret_cast<FInstallStructs>(
			FPlatformProcess::GetDllExport(Handle, TEXT("UEClingInstallScriptStructs"))) : nullptr;
		Functions::FPlan Routes;
		if (!Select || (Definitions.Classes.IsEmpty() ? !InstallStructs : !Install) ||
			(Result && (!Routes.Read(*Result, Dll, false, Detail) || !Routes.Bind(Handle, Detail))) ||
			!Select(*Definitions.SessionPackage))
		{
			if (Handle)
			{
				FPlatformProcess::FreeDllHandle(Handle);
			}
			IFileManager::Get().Delete(*Copy);
			Detail = TEXT("The build cannot register a separate session package. Rebuild with matching script tools.");
			return false;
		}
		Pinned.Add(Handle);
		Routes.Commit(false);
		const bool bInstalled = Definitions.Classes.IsEmpty() ? InstallStructs() : Install() != nullptr;
		UPackage* Package = FindPackage(nullptr, *Definitions.SessionPackage);
		if (Package)
		{
			Package->SetFlags(RF_Transient);
			Package->SetPackageFlags(PKG_EditorOnly);
		}
		if (!bInstalled || !Package || !Validate(Definitions))
		{
			Detail = TEXT("UE did not confirm every type in the separate session package.");
			return false;
		}
		for (const FSourceClass& Entry : Definitions.Classes)
		{
			UClass* Type = FindObjectSafe<UClass>(nullptr, *ActualPath(Definitions, Entry.ClassPath));
			if (!Type || Type->GetOutermost() != Package)
			{
				Detail = TEXT("The class was not registered in its session package.");
				return false;
			}
			Type->SetFlags(RF_Transient);
			Type->ClassFlags |= CLASS_Hidden | CLASS_HideDropDown | CLASS_Transient;
			Type->SetMetaData(TEXT("BlueprintType"), TEXT("false"));
			Type->SetMetaData(TEXT("IsBlueprintBase"), TEXT("false"));
		}
		for (const FSourceClass& Entry : Definitions.Structs)
		{
			UScriptStruct* Type = FindObjectSafe<UScriptStruct>(nullptr, *ActualPath(Definitions, Entry.ClassPath));
			if (!Type || Type->GetOutermost() != Package)
			{
				Detail = TEXT("The struct was not registered in its session package.");
				return false;
			}
			Type->SetFlags(RF_Transient);
			Type->SetMetaData(TEXT("BlueprintType"), TEXT("false"));
		}
		Packages.Add(Definitions.Generation, Definitions.SessionPackage);
	}
	Detail = FString::Printf(TEXT("Session types ready in %s (%d classes, %d structs)."),
		*Definitions.SessionPackage, Definitions.Classes.Num(), Definitions.Structs.Num());
	Publish(MoveTemp(Definitions));
	return true;
}
}
#endif
}
