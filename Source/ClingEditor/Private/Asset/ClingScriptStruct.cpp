#include "Asset/ClingScriptStruct.h"
#include "Asset/ClingStructDocument.h"
#include "Asset/ClingStructLibrary.h"
#include "Asset/ClingScriptDefaults.h"
#include "CppHighLight/ClingScriptKeywords.h"

#include "Asset/ClingTypedScriptSource.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ClingFileScriptWorkspace.h"
#include "Containers/StringConv.h"
#include "HAL/FileManager.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/App.h"
#include "Misc/DataValidation.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"
#include "UObject/CoreRedirects.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "UObject/UObjectIterator.h"

namespace ClingScriptStructPrivate
{
bool IsIdentifier(const FString& Value)
{
	if (Value.IsEmpty() || Value.Len() > 96 || Value.Contains(TEXT("__")) || ClingScriptSyntax::IsKeyword(Value)) return false;
	for (int32 Index = 0; Index < Value.Len(); ++Index)
	{
		const TCHAR C = Value[Index];
		if ((C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z')) continue;
		if (Index > 0 && ((C >= '0' && C <= '9') || C == '_')) continue;
		return false;
	}
	return true;
}

FString SuggestedType(const FString& Package)
{
	TArray<FString> Parts;
	Package.Mid(6).ParseIntoArray(Parts, TEXT("/"), true);
	FString Name = TEXT("F");
	for (FString& Part : Parts)
	{
		Part[0] = FChar::ToUpper(Part[0]);
		Name += Part;
	}
	return Name;
}

// The plugin's UHT exporter already lists all headers in the active Editor target, including private headers.
// Cache that list across compile clicks. The worker also checks the actual manifest before invoking UHT.
const TMap<FString, FString>& TargetHeaders()
{
	static TMap<FString, FString> Headers;
	static FDateTime Stamp;
	const auto Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	if (!Plugin) return Headers;
	const FString File = Plugin->GetBaseDir() / TEXT("UEClingUhtDependencies.tsv");
	const FDateTime Current = IFileManager::Get().GetTimeStamp(*File);
	if (Current == Stamp) return Headers;
	Headers.Reset();
	TArray<FString> Rows;
	if (FFileHelper::LoadFileToStringArray(Rows, *File) && !Rows.IsEmpty() && Rows[0].StartsWith(TEXT("UEClingUHT1\t")))
	{
		for (int32 I = 1; I < Rows.Num(); ++I)
		{
			int32 End;
			if (!Rows[I].FindChar(TEXT('\t'), End)) continue;
			FString Path = Rows[I].Left(End);
			FPaths::NormalizeFilename(Path);
			Headers.Add(FPaths::GetCleanFilename(Path).ToLower(), Path);
		}
		Stamp = Current;
	}
	return Headers;
}

// Match the same #include directive as CreateTypedProfile, not comments or normal forwarding headers.
bool IsReflectionHeader(const FString& Text, const FString& Name)
{
	const FString Target = Name + TEXT(".generated.h");
	TArray<FString> Lines;
	Text.ParseIntoArrayLines(Lines);
	for (FString& Line : Lines)
	{
		Line.TrimStartInline();
		if (!Line.RemoveFromStart(TEXT("#"))) continue;
		Line.TrimStartInline();
		if (!Line.RemoveFromStart(TEXT("include"), ESearchCase::CaseSensitive)) continue;
		Line.TrimStartInline();
		if (Line.StartsWith(TEXT("\"") + Target + TEXT("\""))) return true;
		int32 Close;
		if (Line.StartsWith(TEXT("<")) && Line.FindChar(TEXT('>'), Close)
			&& Line.Mid(1, Close - 1).TrimStartAndEnd().Equals(Target, ESearchCase::IgnoreCase)) return true;
	}
	return false;
}

// A content checksum detects accidental edits in the generated file, including edits made between editor sessions.
FString Stamp(const FGuid& Owner, const FString& Body)
{
	const FTCHARToUTF8 Utf8(*Body);
	return UClingScriptStruct::HeaderMarker + Owner.ToString(EGuidFormats::Digits)
		+ TEXT(" ") + FMD5::HashBytes(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
}

FString FieldDeclaration(const FClingStructField& Field, FString& Type, const FString* PropertyMacro)
{
	FString Default;
	FClingScriptDefault Literal;
	auto Real = [](double Value, bool bSingle)
	{
		FString Text = bSingle ? FString::Printf(TEXT("%.9g"), Value) : FString::Printf(TEXT("%.17g"), Value);
		if (!Text.Contains(TEXT(".")) && !Text.Contains(TEXT("e"))) Text += bSingle ? TEXT(".") : TEXT(".0");
		if (bSingle) Text += TEXT("f");
		return Text;
	};
	switch (Field.Type)
	{
	case EClingStructField::Int32: Type = TEXT("int32"); Default = FString::FromInt(Field.InitialInteger); break;
	case EClingStructField::Int64:
		Type = TEXT("int64");
		Default = Field.InitialInt64 == MIN_int64 ? TEXT("MIN_int64") : LexToString(Field.InitialInt64);
		break;
	case EClingStructField::Float: Type = TEXT("float"); Default = Real(Field.InitialFloat, true); break;
	case EClingStructField::Double: Type = TEXT("double"); Default = Real(Field.InitialDouble, false); break;
	case EClingStructField::Bool: Type = TEXT("bool"); Default = Field.bInitialBool ? TEXT("true") : TEXT("false"); break;
	case EClingStructField::Name:
		Type = TEXT("FName");
		Literal.String = Field.InitialName.ToString();
		if (!Field.InitialName.IsNone()) Default = Literal.Literal(Type);
		break;
	case EClingStructField::String:
	case EClingStructField::Text:
		Type = Field.Type == EClingStructField::String ? TEXT("FString") : TEXT("FText");
		Literal.String = Field.Type == EClingStructField::String ? Field.InitialString : Field.InitialText;
		if (!Literal.String.IsEmpty()) Default = Literal.Literal(Type);
		break;
	case EClingStructField::Vector:
		Type = TEXT("FVector");
		Literal.Number[0] = Field.InitialVector.X;
		Literal.Number[1] = Field.InitialVector.Y;
		Literal.Number[2] = Field.InitialVector.Z;
		Default = Field.InitialVector == FVector::ZeroVector ? TEXT("FVector::ZeroVector") : Literal.Literal(Type);
		break;
	case EClingStructField::Rotator:
		Type = TEXT("FRotator");
		Literal.Number[0] = Field.InitialRotator.Pitch;
		Literal.Number[1] = Field.InitialRotator.Yaw;
		Literal.Number[2] = Field.InitialRotator.Roll;
		Default = Field.InitialRotator == FRotator::ZeroRotator ? TEXT("FRotator::ZeroRotator") : Literal.Literal(Type);
		break;
	case EClingStructField::LinearColor:
		Type = TEXT("FLinearColor");
		Literal.Number[0] = Field.InitialColor.R;
		Literal.Number[1] = Field.InitialColor.G;
		Literal.Number[2] = Field.InitialColor.B;
		Literal.Number[3] = Field.InitialColor.A;
		Default = Field.InitialColor == FLinearColor::Black ? TEXT("FLinearColor::Black") : Literal.Literal(Type);
		break;
	case EClingStructField::ScriptStruct: break;
	default: return {};
	}
	if (Type.IsEmpty()) return {};
	if (Field.bArray)
	{
		Type = TEXT("TArray<") + Type + TEXT(">");
		Default.Reset();
	}
	const FString Macro = PropertyMacro ? *PropertyMacro : TEXT("UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=\"Script\")");
	return TEXT("    ") + Macro + TEXT("\n    ") + Type
		+ TEXT(" ") + Field.Name + (Default.IsEmpty() ? FString() : TEXT(" = ") + Default) + TEXT(";\n");
}
}

// Each definition owns a single UHT input. Keep previous include paths as non-reflected aliases on moves.
struct FClingStructExport
{
	bool bRequireAppliedText = false;
	struct FOutput
	{
		FString Type;
		FString Include;
		TMap<FName, FString> FieldTypes;
		FString ParentIdentity;
		FString Wrappers;
		TArray<FString> SignatureIncludes;
	};
	TMap<const UClingScriptStruct*, FOutput> Finished;
	TSet<const UClingScriptStruct*> Visiting;
	TArray<UClingScriptStruct*> Dependencies;
	TArray<UClingScriptStruct*> SignatureDependencies;
	TSet<FString> Paths;
	TArray<ClingTypedScriptAssets::FSource> Sources;
	FText Error;

	bool Fail(const FString& Message)
	{
		Error = FText::FromString(Message);
		return false;
	}

	bool CheckProject()
	{
		using namespace ClingScriptStructPrivate;
		// Field and parent dependencies must be acyclic. Signatures use
		// forward declarations. Finish each data layout before traversing
		// additional signature edges, including mutually referring types.
		for (int32 I = 0; I < SignatureDependencies.Num(); ++I)
		{
			auto* Peer = SignatureDependencies[I];
			if (Finished.Contains(Peer)) continue;
			if (!Visit(*Peer)) return false;
			Dependencies.Add(Peer);
		}
		TMap<FString, FString> Headers, Types;
		bool bLibrary = false;
		if (!StageLibrary(bLibrary)) return false;
		if (bLibrary)
		{
			const FString Name = FString(FClingStructLibrary::Stem) + TEXT(".h");
			if (const auto* Native = TargetHeaders().Find(Name.ToLower()))
				return Fail(Name + TEXT(" is already used by ") + *Native);
			Headers.Add(Name.ToLower(), FClingStructLibrary::Prefix());
			Types.Add((FString(TEXT("F")) + FClingStructLibrary::Stem).ToLower(), FClingStructLibrary::Prefix());
		}
		auto Conflict = [this](const FString& Name, const FString& First, const FString& Second)
		{
			return Fail(TEXT("Script Struct names must be unique across the project. ") + Name +
				TEXT(" conflicts between ") + First + TEXT(" and ") + Second + TEXT(". Rename one before compiling."));
		};
		auto Check = [&](const FString& Package, const FString& Type, bool bReserve)
		{
			if (!Package.StartsWith(TEXT("/Game/"))) return true;
			const FString Header = FPackageName::GetLongPackageAssetName(Package) + TEXT(".h");
			const FString Key = Header.ToLower();
			const FString TypeKey = Type.ToLower();
			if (const auto* Other = Headers.Find(Key); Other && !Other->Equals(Package, ESearchCase::IgnoreCase))
				return Conflict(Header, *Other, Package);
			if (const auto* Other = Types.Find(TypeKey); Other && !Other->Equals(Package, ESearchCase::IgnoreCase))
				return Conflict(Type, *Other, Package);
			if (bReserve)
			{
				if (const auto* Native = TargetHeaders().Find(Key)) return Conflict(Header, Package, *Native);
				Headers.Add(Key, Package);
				Types.Add(TypeKey, Package);
			}
			return true;
		};
		for (const auto& Pair : Finished)
			if (!Check(Pair.Key->GetPackage()->GetName(), Pair.Value.Type, true)) return false;

		// The registry covers unloaded definitions. In-memory objects take precedence for unsaved edits.
		IAssetRegistry& Registry = FAssetRegistryModule::GetRegistry();
		if (Registry.IsLoadingAssets()) return Fail(TEXT("Wait for project asset discovery to finish, then compile again."));
		TSet<FName> Loaded;
		for (TObjectIterator<UClingScriptStruct> It; It; ++It)
		{
			if (!It->IsAsset() || It->HasAnyFlags(RF_Transient)) continue;
			const UPackage* Package = It->GetPackage();
			Loaded.Add(Package->GetFName());
			if (!Check(Package->GetName(), It->CppType.IsEmpty() ? SuggestedType(Package->GetName()) : It->CppType, false)) return false;
		}
		TArray<FAssetData> Assets;
		Registry.GetAssetsByClass(UClingScriptStruct::StaticClass()->GetClassPathName(), Assets);
		for (const FAssetData& Asset : Assets)
		{
			if (Loaded.Contains(Asset.PackageName)) continue;
			const FString Package = Asset.PackageName.ToString();
			FString Type;
			Asset.GetTagValue(GET_MEMBER_NAME_CHECKED(UClingScriptStruct, CppType), Type);
			if (!Check(Package, Type.IsEmpty() ? SuggestedType(Package) : Type, false)) return false;
		}

		// Read only matching filenames. Paths staged above already passed the ownership and content checks.
		for (const FString& Path : ClingTypedScriptAssets::FindScriptSourceFiles(FPaths::ProjectDir() / ClingFileScripts::SourceDirectory()))
		{
			const FString Name = FPaths::GetCleanFilename(Path);
			const auto* Owner = Headers.Find(Name.ToLower());
			if (!Owner) continue;
			FString Relative;
			if (!ClingTypedScriptAssets::MakeProjectRelativeSourcePath(Path, FPaths::ProjectDir(), Relative))
				return Fail(TEXT("Cannot check script header ") + Path);
			if (Paths.Contains(Relative.ToLower())) continue;
			FString Text;
			if (!FFileHelper::LoadFileToString(Text, *Path)) return Fail(TEXT("Cannot read script header ") + Path);
			if (IsReflectionHeader(Text, FPaths::GetBaseFilename(Name))) return Conflict(Name, *Owner, Relative);
		}
		return true;
	}

	// Native properties are serialized by name. Equal offsets do not protect a saved Blueprint override.
	bool CheckSavedFields(const UClingScriptStruct& Asset, const FString& Type, const TMap<FName, FString>& Current)
	{
		const FName Package(*FString::Printf(TEXT("/Script/%sScripts"), FApp::GetProjectName()));
		const FName Owner(*Type.Mid(1));
		TSet<FName> Used;
		for (const auto& Pair : Asset.SavedFields)
		{
			const FCoreRedirectObjectName Old(Pair.Key, Owner, Package);
			FName Target = Pair.Key;
			if (!Current.Contains(Target))
			{
				const auto Redirect = FCoreRedirects::GetRedirectedName(ECoreRedirectFlags::Type_Property, Old);
				if (Redirect.OuterName == Owner && Redirect.PackageName == Package) Target = Redirect.ObjectName;
			}
			const FString* NewType = Current.Find(Target);
			if (!NewType || Used.Contains(Target))
			{
				return Fail(TEXT("Saved Blueprints may lose ") + Old.ToString()
					+ TEXT(". Restore the field or load a one-to-one PropertyRedirects rule before compiling a rename."));
			}
			if (!Pair.Value.IsEmpty() && Pair.Value != *NewType)
			{
				return Fail(TEXT("Changing the type of ") + Old.ToString() + TEXT(" from ") + Pair.Value
					+ TEXT(" to ") + *NewType + TEXT(" requires a data migration."));
			}
			Used.Add(Target);
		}
		return true;
	}

	bool Stage(const FGuid& Owner, const FString& RelativePath, const FString& Body, bool bExistingAlias = false)
	{
		ClingTypedScriptAssets::FSource File;
		if (!ClingTypedScriptAssets::LoadSource(RelativePath, File, Error)) return false;
		if (bExistingAlias && !File.bExists) return true;
		return StageLoaded(Owner, MoveTemp(File), Body);
	}

	bool StageLoaded(const FGuid& Owner, ClingTypedScriptAssets::FSource&& File, const FString& Body)
	{
		using namespace ClingScriptStructPrivate;
		const FString& RelativePath = File.RelativePath;
		const FString Key = RelativePath.ToLower();
		if (Paths.Contains(Key)) return Fail(TEXT("Two definitions target the same file: ") + RelativePath);
		Paths.Add(Key);
		if (File.bExists)
		{
			FString Marker, Previous;
			if (!File.Text.Split(TEXT("\n"), &Marker, &Previous) || !Marker.Equals(Stamp(Owner, Previous), ESearchCase::CaseSensitive))
			{
				return Fail(TEXT("File belongs to another definition or was edited outside UECling. Kept ") + RelativePath);
			}
		}
		File.Text = Stamp(Owner, Body) + TEXT("\n") + Body;
		Sources.Add(MoveTemp(File));
		return true;
	}

	bool StageLibrary(bool& bNeeded)
	{
		using namespace ClingScriptStructPrivate;
		FClingStructLibrary Library;
		const FString Path = FClingStructLibrary::Prefix();
		const FGuid Owner = FClingStructLibrary::Owner();
		ClingTypedScriptAssets::FSource Header;
		if (!ClingTypedScriptAssets::LoadSource(Path + TEXT(".h"), Header, Error)) return false;
		for (const auto& Pair : Finished)
			bNeeded |= !Pair.Value.Wrappers.IsEmpty();
		if (Header.bExists)
		{
			FString Marker, Previous;
			if (!Header.Text.Split(TEXT("\n"), &Marker, &Previous) ||
				!Marker.Equals(Stamp(Owner, Previous), ESearchCase::CaseSensitive) || !Library.Restore(Previous))
			{
				if (!bNeeded && !Header.Text.StartsWith(UClingScriptStruct::HeaderMarker)) return true;
				return Fail(TEXT("Script Struct library was edited or is not owned by this exporter. Kept ") + Header.RelativePath);
			}
		}
		for (const auto& Pair : Finished)
		{
			const FString Id = Pair.Key->GetDefinitionId().ToString(EGuidFormats::Digits);
			bNeeded |= Library.Sections.Remove(Id) != 0;
			if (!Pair.Value.Wrappers.IsEmpty())
				Library.Sections.Add(Id, FClingStructLibrary::FSection{Pair.Value.Include, Pair.Value.Wrappers, Pair.Value.SignatureIncludes});
		}
		if (!bNeeded) return true;
		// Stage the snapshot we read. SaveSources verifies the original bytes
		// again before publishing the library, its TU and each mirrored header.
		return StageLoaded(Owner, MoveTemp(Header), Library.Render()) &&
			Stage(Owner, Path + TEXT(".cpp"), TEXT("#include \"ClingScriptStructLibrary.h\"\n"));
	}

	bool CheckBase(const UClingScriptStruct& Asset, const FString& Type, const FClingStructParent& Parent,
		const TMap<FName, FString>& Fields, ClingScriptStructPrivate::FResolvedParent& Resolved)
	{
		using namespace ClingScriptStructPrivate;
		FString Why;
		if (!ResolveParent(Parent, Resolved, Why)) return Fail(Why);
		if (Asset.bPublished && !Resolved.Identity.Equals(Asset.PublishedParent, ESearchCase::CaseSensitive))
			return Fail(TEXT("Changing the base of a published Script Struct requires migration. Keep the original base of ") + Type);
		TSet<const UClingScriptStruct*> Seen{&Asset};
		FResolvedParent Current = Resolved;
		while (const UClingScriptStruct* Script = Current.Script)
		{
			if (Seen.Contains(Script) || Current.Type.Equals(Type, ESearchCase::IgnoreCase))
				return Fail(TEXT("Circular struct inheritance at ") + Script->GetPathName());
			Seen.Add(Script);
			for (const auto& Field : Script->Fields)
				if (IsIdentifier(Field.Name) && Fields.Contains(FName(*Field.Name)))
					return Fail(Type + TEXT(" shadows an inherited field: ") + Field.Name);
			if (!ResolveParent(Script->ParentStruct, Current, Why)) return Fail(Why);
		}
		if (Current.Native)
		{
			if (Current.Type.Equals(Type, ESearchCase::IgnoreCase))
				return Fail(TEXT("A struct cannot inherit its own type: ") + Type);
			for (TFieldIterator<FProperty> It(Current.Native); It; ++It)
				if (Fields.Contains(It->GetFName()))
					return Fail(Type + TEXT(" shadows an inherited field: ") + It->GetName());
		}
		return true;
	}

	bool Visit(const UClingScriptStruct& Asset)
	{
		using namespace ClingScriptStructPrivate;
		const FString Package = Asset.GetPackage()->GetName();
		if (bRequireAppliedText && Asset.bHasDeclarationDraft)
			return Fail(TEXT("Apply or discard the C++ draft before exporting ") + Package);
		if (Visiting.Contains(&Asset)) return Fail(TEXT("Circular struct dependency at ") + Package);
		Visiting.Add(&Asset);
		if (!Asset.DefinitionId.IsValid() || !Asset.IsAsset() || !Package.StartsWith(TEXT("/Game/"), ESearchCase::CaseSensitive)
			|| !FPackageName::IsValidLongPackageName(Package) || Package.Contains(TEXT("\""))
			|| FPackageName::GetLongPackageAssetName(Package) != Asset.GetName())
		{
			return Fail(TEXT("Create a top-level Script Struct under the project's Content folder. Invalid asset: ") + Package);
		}
		const FString Include = Package.Mid(1) + TEXT(".h");
		const FString Type = Asset.CppType.IsEmpty() ? SuggestedType(Package) : Asset.CppType;
		if (!IsIdentifier(Type) || Type.Len() < 2 || Type[0] != 'F' || Type[1] < 'A' || Type[1] > 'Z')
		{
			return Fail(Package + TEXT(" needs a unique C++ type name, for example FCombatDamage."));
		}
		if (Asset.bPublished && !Type.Equals(Asset.PublishedType, ESearchCase::CaseSensitive))
		{
			return Fail(TEXT("Changing a published type requires migration. Keep ") + Asset.PublishedType);
		}
		if (Asset.Fields.IsEmpty() && Asset.ParentStruct.Kind == EClingStructParent::None)
			return Fail(Package + TEXT(" needs at least one field or a base struct."));
		TMap<FName, FString> FieldTypes;
		FClingStructDocument::FExport Source;
		FString Reason;
		if (!FClingStructDocument::ExportDeclaration(Asset, Type, Source, Reason)) return Fail(Reason);
		if (Source.Names.Contains(FName(*Type))) return Fail(TEXT("A method cannot be named after ") + Type);
		TArray<FString>& Includes = Source.Includes;
		FString Members;
		for (const FClingStructField& Field : Asset.Fields)
		{
			if (!IsIdentifier(Field.Name)) return Fail(Package + TEXT(" has an invalid field: ") + Field.Name);
			const FName Name(*Field.Name);
			if (Name.IsNone() || FieldTypes.Contains(Name) || Field.Name == Type || Field.Name == TEXT("StaticStruct") ||
				Field.Name == TEXT("Super") || Source.Names.Contains(Name))
			{
				return Fail(Package + TEXT(" has a duplicate or invalid field: ") + Field.Name);
			}
			FString MemberType;
			if (Field.Type == EClingStructField::ScriptStruct)
			{
				UClingScriptStruct* Child = Field.Struct.LoadSynchronous();
				if (!Child) return Fail(Package + TEXT(" needs a struct for field ") + Field.Name);
				if (!Finished.Contains(Child))
				{
					if (!Visit(*Child)) return false;
					Dependencies.Add(Child);
				}
				const FOutput& Output = Finished.FindChecked(Child);
				MemberType = Output.Type;
				Includes.AddUnique(Output.Include);
			}
			const FString Declaration = FieldDeclaration(Field, MemberType, Source.PropertyMacros.Find(Name));
			if (Declaration.IsEmpty()) return Fail(Package + TEXT(" has an unsupported field: ") + Field.Name);
			FieldTypes.Add(Name, MemberType);
			Members += Declaration;
		}
		FResolvedParent Parent;
		if (!CheckBase(Asset, Type, Asset.ParentStruct, FieldTypes, Parent) || !CheckSavedFields(Asset, Type, FieldTypes)) return false;
		if (Parent.Script && !Finished.Contains(Parent.Script))
		{
			if (!Visit(*Parent.Script)) return false;
			Dependencies.Add(Parent.Script);
		}
		if (!Parent.Include.IsEmpty()) Includes.AddUnique(Parent.Include);
		if (Includes.Contains(Include)) return Fail(Package + TEXT(" cannot include itself."));

		FString Forward, Implementation = TEXT("#include \"") + Include + TEXT("\"\n");
		TArray<FString> SignatureIncludes;
		Source.SignatureTypes.KeySort([](const FString& A, const FString& B) { return A < B; });
		for (const auto& Pair : Source.SignatureTypes)
		{
			auto* Peer = Pair.Value.LoadSynchronous();
			if (!Peer || Peer == &Asset) return Fail(Package + TEXT(" has an invalid method type: ") + Pair.Key);
			const FString PeerPackage = Peer->GetPackage()->GetName();
			if ((Peer->CppType.IsEmpty() ? SuggestedType(PeerPackage) : Peer->CppType) != Pair.Key)
				return Fail(Package + TEXT(" needs the current name of ") + PeerPackage);
			SignatureDependencies.AddUnique(Peer);
			const FString Header = PeerPackage.Mid(1) + TEXT(".h");
			if (Includes.Contains(Header)) continue;
			Forward += TEXT("struct ") + Pair.Key + TEXT(";\n");
			Implementation += TEXT("#include \"") + Header + TEXT("\"\n");
			SignatureIncludes.Add(Header);
		}
		if (!Forward.IsEmpty()) Forward += TEXT("\n");
		FString Native = TEXT("#pragma once\n#include \"CoreMinimal.h\"\n");
		for (const FString& Child : Includes) Native += TEXT("#include \"") + Child + TEXT("\"\n");
		Native += TEXT("#include \"") + Asset.GetName() + TEXT(".generated.h\"\n\n") + Forward + TEXT("USTRUCT(BlueprintType)\nstruct ")
			+ Type + (Parent.Type.IsEmpty() ? FString() : TEXT(" : public ") + Parent.Type)
			+ TEXT("\n{\n    GENERATED_BODY()\n\n") + Members + Source.Declarations + TEXT("};\n");
		if (!Stage(Asset.DefinitionId, ClingFileScripts::SourceDirectory() / Include, Native)) return false;
		// A fixed type-based path avoids duplicate source stems after moving
		// an asset. Never leave definitions behind when the last method goes.
		const FString Unit = ClingFileScripts::SourceDirectory() / TEXT("UEClingGenerated/ClingMethods_") + Type + TEXT(".cpp");
		if (!Source.Definitions.IsEmpty())
		{
			if (!Stage(Asset.DefinitionId, Unit, Implementation + Source.Definitions)) return false;
		}
		else if (Asset.bPublished && !Stage(Asset.DefinitionId, Unit, TEXT("// No out-of-line methods.\n"), true)) return false;
		if (Asset.bPublished)
		{
			const FString Alias = TEXT("#pragma once\n#include \"") + Include + TEXT("\"\n");
			if (!Asset.IncludePath.Equals(Include, ESearchCase::IgnoreCase))
			{
				if (!Asset.IncludePath.StartsWith(TEXT("Game/")) || Asset.IncludePath.Contains(TEXT(".."))
					|| !Asset.IncludePath.EndsWith(TEXT(".h"))) return Fail(TEXT("Invalid previous include for ") + Package);
				if (!Stage(Asset.DefinitionId, ClingFileScripts::SourceDirectory() / Asset.IncludePath, Alias, true)) return false;
			}
			// Pre-mirror prototypes put the definition here. Retire that UHT input only if it is still ours.
			if (!Stage(Asset.DefinitionId, ClingFileScripts::SourceDirectory() / TEXT("UEClingStructs/Cling_") + Type + TEXT(".h"), Alias, true)) return false;
		}
		Finished.Add(&Asset, FOutput{Type, Include, MoveTemp(FieldTypes), MoveTemp(Parent.Identity),
			MoveTemp(Source.Wrappers), MoveTemp(SignatureIncludes)});
		Visiting.Remove(&Asset);
		return true;
	}
};

void UClingScriptStruct::PostInitProperties()
{
	Super::PostInitProperties();
	if (!HasAnyFlags(RF_ClassDefaultObject | RF_NeedLoad) && !DefinitionId.IsValid()) DefinitionId = FGuid::NewGuid();
}

void UClingScriptStruct::PostLoad()
{
	Super::PostLoad();
	// Early experimental assets only stored the authoring fields. Do not synchronously load
	// soft dependencies while a package is deserializing.
	if (bPublished && GeneratedFields.IsEmpty())
	{
		for (const auto& Field : Fields)
		{
			FString Type;
			ClingScriptStructPrivate::FieldDeclaration(Field, Type);
			GeneratedFields.Add(FName(*Field.Name), Type);
		}
	}
	SavedFields = GeneratedFields;
}

void UClingScriptStruct::PostSaveRoot(FObjectPostSaveRootContext Context)
{
	Super::PostSaveRoot(Context);
	if (Context.SaveSucceeded() && !Context.IsCooking() && !(Context.GetSaveFlags() & SAVE_FromAutosave))
	{
		SavedFields = GeneratedFields;
	}
}

void UClingScriptStruct::PostDuplicate(EDuplicateMode::Type DuplicateMode)
{
	Super::PostDuplicate(DuplicateMode);
	if (DuplicateMode != EDuplicateMode::PIE)
	{
		DefinitionId = FGuid::NewGuid();
		bPublished = false;
		PublishedType.Reset();
		PublishedParent.Reset();
		GeneratedFields.Reset();
		SavedFields.Reset();
		CppType.Reset();
		IncludePath.Reset();
	}
}

EDataValidationResult UClingScriptStruct::IsDataValid(FDataValidationContext& Context) const
{
	const EDataValidationResult Parent = Super::IsDataValid(Context);
	FClingStructExport Plan;
	if (!Plan.Visit(*this) || !Plan.CheckProject())
	{
		Context.AddError(Plan.Error);
		return EDataValidationResult::Invalid;
	}
	return Parent == EDataValidationResult::Invalid ? Parent : EDataValidationResult::Valid;
}

bool UClingScriptStruct::ValidateDeclaration(const FString& Type, const FClingStructParent& Parent,
	const TMap<FName, FString>& ProposedFields, FString& Error) const
{
	if (bPublished && !Type.Equals(PublishedType, ESearchCase::CaseSensitive))
	{
		Error = TEXT("Keep the published type ") + PublishedType;
		return false;
	}
	FClingStructExport Plan;
	ClingScriptStructPrivate::FResolvedParent Resolved;
	if (Plan.CheckBase(*this, Type, Parent, ProposedFields, Resolved) && Plan.CheckSavedFields(*this, Type, ProposedFields)) return true;
	Error = Plan.Error.ToString();
	return false;
}

#if WITH_DEV_AUTOMATION_TESTS
bool UClingScriptStruct::PreviewHeadersForTest(TArray<FString>& Text, FText& Error) const
{
	FClingStructExport Plan;
	Plan.bRequireAppliedText = true;
	if (!Plan.Visit(*this) || !Plan.CheckProject())
	{
		Error = Plan.Error;
		return false;
	}
	for (const auto& Header : Plan.Sources) Text.Add(Header.Text);
	return true;
}
#endif

bool UClingScriptStruct::GenerateHeaders(FText& Error)
{
	FClingStructExport Plan;
	Plan.bRequireAppliedText = true;
	if (!Plan.Visit(*this) || !Plan.CheckProject())
	{
		Error = Plan.Error;
		return false;
	}
	const bool bChanged = Plan.Sources.ContainsByPredicate([](const auto& Source) { return Source.IsModified(); });
	if (!ClingTypedScriptAssets::SaveSources(Plan.Sources, Error, ClingTypedScriptAssets::ESourceWriter::ScriptStruct)) return false;
	// Apply only after all files have been validated and saved. Dependencies come before their users.
	Plan.Dependencies.Add(this);
	for (UClingScriptStruct* Definition : Plan.Dependencies)
	{
		UClingScriptStruct& Asset = *Definition;
		auto& Output = Plan.Finished.FindChecked(Definition);
		if (!Asset.bPublished || Asset.CppType != Output.Type || Asset.IncludePath != Output.Include
			|| !Asset.GeneratedFields.OrderIndependentCompareEqual(Output.FieldTypes))
		{
			Asset.Modify();
			Asset.CppType = Asset.PublishedType = Output.Type;
			Asset.PublishedParent = MoveTemp(Output.ParentIdentity);
			Asset.IncludePath = Output.Include;
			Asset.GeneratedFields = MoveTemp(Output.FieldTypes);
			Asset.bPublished = true;
		}
	}
	// Saving changed files already requested one build. A deliberate retry also works with unchanged sources.
	if (!bChanged)
	{
		const FString Phase = ClingFileScripts::GetStatus().Phase;
		if (Phase != TEXT("queued") && Phase != TEXT("building")) ClingFileScripts::RequestBuild();
	}
	return true;
}

void UClingScriptStruct::CompileScriptStruct()
{
	FText Error;
	if (!GenerateHeaders(Error))
	{
		LastRequest = Error.ToString();
		UE_LOG(LogTemp, Warning, TEXT("Cling Script Struct: %s"), *LastRequest);
		return;
	}
	LastRequest = TEXT("Headers ready. Check Script Build Status for compilation. Save the changed definition assets.");
}
