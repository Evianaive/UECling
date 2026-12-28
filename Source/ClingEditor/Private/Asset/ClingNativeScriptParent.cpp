#include "Asset/ClingScriptBlueprintFactory.h"

#include "Asset/ClingTypedScriptSource.h"
#include "ClingFileScriptWorkspace.h"
#include "Components/ActorComponent.h"
#include "GameFramework/Actor.h"
#include "Misc/Crc.h"
#include "Misc/Paths.h"

#define LOCTEXT_NAMESPACE "ClingNativeScriptParent"

namespace
{
FString ParentInclude(const UClass& Base)
{
	if (&Base == UObject::StaticClass()) return TEXT("UObject/Object.h");
	if (&Base == AActor::StaticClass()) return TEXT("GameFramework/Actor.h");
	if (&Base == UActorComponent::StaticClass()) return TEXT("Components/ActorComponent.h");
	FString Path = Base.GetMetaData(TEXT("IncludePath"));
	if (Path.IsEmpty())
	{
		Path = Base.GetMetaData(TEXT("ModuleRelativePath"));
		if (!Path.RemoveFromStart(TEXT("Public/"))) Path.RemoveFromStart(TEXT("Classes/"));
	}
	FPaths::NormalizeFilename(Path);
	if (!Path.EndsWith(TEXT(".h")) || !FPaths::IsRelative(Path) || Path.StartsWith(TEXT("Private/")) ||
		Path.Contains(TEXT("..")) || Path.Contains(TEXT(":")) || Path.Contains(TEXT("\"")) ||
		Path.Contains(TEXT("\r")) || Path.Contains(TEXT("\n"))) return {};
	return Path;
}

FString ScriptStem(FName Name, const UClass& Base)
{
	const FString Stem = Name.ToString();
	bool bIdentifier = !Stem.IsEmpty() && Stem.Len() <= 80 && !FChar::IsDigit(Stem[0]) &&
		!Stem.StartsWith(TEXT("_")) && !Stem.Contains(TEXT("__"));
	for (const TCHAR C : Stem)
	{
		if (!((C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z') || (C >= '0' && C <= '9') || C == '_'))
			bIdentifier = false;
	}
	// Preserve the asset's display name even when it isn't a legal C++ or
	// Windows filename. Never write a class that derives from itself.
	if (!bIdentifier || Base.GetFName() == Name || Stem.Equals(TEXT("registration"), ESearchCase::IgnoreCase) ||
		!FPaths::ValidatePath(Stem + TEXT(".h")))
		return FString::Printf(TEXT("BP_%08X"), FCrc::StrCrc32(*Stem));
	return Stem;
}
}

UClass* UClingScriptBlueprintFactory::CreateNativeParent(UClass& Base, FName AssetName, FString& Header, FText& Error)
{
	using namespace ClingTypedScriptAssets;
	if (!ClingFileScripts::CanReinstanceTypedScript().IsBound() || !ClingFileScripts::CanReinstanceTypedScript().Execute())
	{
		Error = LOCTEXT("Busy", "Finish loading, editing or playing before creating the script class.");
		return nullptr;
	}
	if (FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json")))
	{
		Error = LOCTEXT("Manual", "This project uses a manual script profile. Build the C++ class in that profile and choose it as the parent.");
		return nullptr;
	}
	const FString Root = ClingFileScripts::SourceDirectory();
	if (!Header.IsEmpty() && FPaths::GetPath(Header) != Root / TEXT("ScriptBlueprints"))
	{
		Error = LOCTEXT("ExternalBase", "Only classes with a header in the ScriptBlueprints source folder can be subclassed here.");
		return nullptr;
	}
	const FString Include = Header.IsEmpty() ? ParentInclude(Base) : FPaths::GetCleanFilename(Header);
	if (Include.IsEmpty())
	{
		Error = FText::Format(LOCTEXT("NoHeader", "No public C++ header was found for {0}. Choose an existing script parent."),
			FText::FromString(Base.GetPathName()));
		return nullptr;
	}
	const FString Stem = ScriptStem(AssetName, Base);
	TArray<UObject*> Candidates;
	StaticFindAllObjectsFastSafe(Candidates, UClass::StaticClass(), FName(*Stem));
	for (const UObject* Candidate : Candidates)
	{
		const auto* Type = Cast<UClass>(Candidate);
		if (IsValid(Type) && Type->HasAnyClassFlags(CLASS_Native))
		{
			Error = FText::Format(LOCTEXT("ClassExists", "The class {0} already exists. Choose a unique script name."),
				FText::FromString(Type->GetPathName()));
			return nullptr;
		}
	}
	const FString Path = Root / TEXT("ScriptBlueprints") / Stem;
	for (const FString& File : FindScriptSourceFiles(FPaths::ProjectDir() / Root))
	{
		if (FPaths::GetBaseFilename(File).Equals(Stem, ESearchCase::IgnoreCase))
		{
			Error = FText::Format(LOCTEXT("Collision", "Script source {0} already exists. Choose its compiled class as the parent or use a unique name."),
				FText::FromString(File));
			return nullptr;
		}
	}
	TArray<FSource> Sources;
	Sources.SetNum(2);
	if (!LoadSource(Path + TEXT(".h"), Sources[0], Error) || !LoadSource(Path + TEXT(".cpp"), Sources[1], Error))
		return nullptr;
	if (Sources[0].bExists || Sources[1].bExists)
	{
		Error = LOCTEXT("Exists", "The script files already exist. Choose a unique name.");
		return nullptr;
	}
	const FString ClassName = Base.GetPrefixCPP() + Stem;
	const FString ParentName = Base.GetPrefixCPP() + Base.GetName();
	Sources[0].Text = FString::Printf(TEXT("#pragma once\n\n#include \"CoreMinimal.h\"\n#include \"%s\"\n#include \"%s.generated.h\"\n\n")
		TEXT("UCLASS(BlueprintType, Blueprintable)\nclass %s : public %s\n{\n    GENERATED_BODY()\n\npublic:\n};\n"),
		*Include, *Stem, *ClassName, *ParentName);
	Sources[1].Text = FString::Printf(TEXT("#include \"%s.h\"\n"), *Stem);
	if (!SaveSources(Sources, Error)) return nullptr;

	FString Detail;
	if (ClingFileScripts::WaitForSavedBuild(Detail))
	{
		const FString ClassPath = ClingFileScripts::GetStartupPackage().ToString() + TEXT(".") + Stem;
		UClass* Native = ClingFileScripts::FindLatestClass(ClassPath);
		if (Native && Native->HasAnyClassFlags(CLASS_Native) && Native->GetPathName() == ClassPath &&
			Native->GetSuperClass() == &Base && IsSupportedParent(Native) &&
			ResolveNativeHeader(*Native, Header) && Header == Sources[0].RelativePath)
			return Native;
		Detail = FString::Printf(TEXT("Expected %s derived from %s."), *ClassPath, *Base.GetPathName());
	}
	// Never bind an asset to a session package or overwrite edits on failure.
	Error = FText::Format(LOCTEXT("Build", "No Blueprint was created. Sources are in {0}. Fix the build, then choose the compiled class as the parent.\n{1}"),
		FText::FromString(Sources[0].RelativePath), FText::FromString(Detail));
	return nullptr;
}

#undef LOCTEXT_NAMESPACE
