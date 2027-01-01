#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptInstanceState.h"
#include "Asset/ClingScriptCatalog.h"
#include "Asset/ClingScriptDefaults.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/ARFilter.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Blueprint/BlueprintSupport.h"
#include "BlueprintEditorLibrary.h"
#include "Engine/LevelScriptActor.h"
#include "KismetCompilerModule.h"
#include "ClingScriptBlueprint.h"
#include "ClingCompileTrace.h"
#include "ClingCompileTimeline.h"
#include "ClingScriptCompileEvents.h"
#include "ClingMethodBuild.h"
#include "Editor.h"
#include "EditorUndoClient.h"
#include "Misc/ITransaction.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/SCS_Node.h"
#include "Components/ActorComponent.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "UObject/UObjectHash.h"
#include "Misc/ScopeExit.h"
#include "ScopedTransaction.h"
#include "HAL/FileManager.h"
#include "Hash/Blake3.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/FileHelper.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectIterator.h"

void FClingScriptDocument::SetDraft(UClingScriptBlueprint& Asset, const FString& Text)
{
	if (Asset.bHasMethodDraft && Asset.MethodDraft.Equals(Text, ESearchCase::CaseSensitive)) return;
	Asset.Modify();
	Asset.bHasMethodDraft = true; // even an intentionally empty document is recoverable
	Asset.MethodDraft = Text;
}

// Generated bindings are referenced by quoted keys. Preserve the previous
// generation while a draft is being edited, even when compilation fails.
static void PruneScriptAssets(UClingScriptBlueprint& Asset)
{
	for (auto It = Asset.ScriptAssets.CreateIterator(); It; ++It)
	{
		const FString Key = TEXT("\"") + It.Key().ToString() + TEXT("\"");
		if (!Asset.MethodDocument.Contains(Key)) It.RemoveCurrent();
	}
}

void FClingScriptDocument::DiscardDraft(UClingScriptBlueprint& Asset)
{
	if (!Asset.bHasMethodDraft) return;
	Asset.Modify();
	Asset.bHasMethodDraft = false;
	Asset.MethodDraft.Reset();
	PruneScriptAssets(Asset);
}

namespace ClingScriptDocument
{
// Undo serializes the graph, but UFunctions and superclass links on the
// generated class are derived state. Rebuild them even after the tab closed.
static constexpr const TCHAR* StructureContext = TEXT("UECling.ScriptBlueprint.Structure");
class FStructureUndo final : public FSelfRegisteringEditorUndoClient
{
	mutable TWeakObjectPtr<UClingScriptBlueprint> Pending;
public:
	virtual bool MatchesContext(const FTransactionContext& Context, const TArray<TPair<UObject*, FTransactionObjectEvent>>&) const override
	{
		if (Context.Context != StructureContext) return false;
		Pending = Cast<UClingScriptBlueprint>(Context.PrimaryObject);
		return Pending.IsValid();
	}
	virtual void PostUndo(bool bSuccess) override
	{
		UClingScriptBlueprint* BP = Pending.Get();
		Pending.Reset();
		if (!bSuccess || !BP || !BP->ParentClass || BP->bBeingCompiled) return;
		FClingScriptCatalog::Invalidate();
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
		FKismetEditorUtilities::CompileBlueprint(BP, EBlueprintCompileOptions::SkipSave |
			EBlueprintCompileOptions::UseDeltaSerializationDuringReinstancing |
			EBlueprintCompileOptions::SkipNewVariableDefaultsDetection);
	}
	virtual void PostRedo(bool bSuccess) override { PostUndo(bSuccess); }
};
static TUniquePtr<FStructureUndo> StructureUndo;
static const TCHAR* EditContext(bool bStructural)
{
	if (!bStructural) return TEXT("UECling.ScriptBlueprint.Method");
	if (!StructureUndo && GEditor) StructureUndo = MakeUnique<FStructureUndo>();
	return StructureContext;
}

static FClingMethodInterface LocalInterface(const FClingScriptDocument& Doc, const UClingScriptBlueprint& Asset)
{
	FClingMethodInterface API;
	API.Type = FString(Asset.ParentClass->GetPrefixCPP()) + Asset.GetName();
	API.AssetPath = Asset.GetPathName();
	API.Includes = Doc.Includes;
	API.Classes.Add(FClingScriptDocument::CppClass(Asset, Doc, Asset.ParentClass));
	for (const auto& Variable : Asset.NewVariables)
	{
		const auto* Field = Doc.Find(Variable.VarName.ToString());
		if (Field) API.Fields.Emplace(Field->Name, Field->Type);
	}
	for (const auto& Member : Doc.Members)
	{
		if (Member.bMethod && Member.HasCallFrame()) API.Methods.Add(Member);
	}
	return API;
}

static void AppendBase(FClingMethodInterface& API, const FClingMethodInterface& Base)
{
	// Only declarations cross this boundary. Method bodies and default values
	// remain with their declaring asset. A nested call resolves that owner anew.
	API.Includes = Base.Includes + TEXT("\n") + API.Includes;
	auto AddOwner = [&](const FString& Member)
	{
		const FName Key(*Member);
		const auto* Path = Base.InheritedOwners.Find(Key);
		API.InheritedOwners.Add(Key, Path ? *Path : Base.AssetPath);
	};
	for (const auto& Field : Base.Fields) AddOwner(Field.Key);
	API.Fields.Append(Base.Fields);
	API.Classes.Insert(Base.Classes, 0);
	for (const auto& Method : Base.Methods)
	{
		// The most derived declaration owns the one public slot for this name.
		if (auto* Local = API.Methods.FindByPredicate([&](const auto& Item) { return Item.Name == Method.Name; }))
		{
			// Keep the derived owner, but publish the original defaults and metadata
			// even when a bare override leaves these out.
			if (Local->bOverride && !Method.IsCppOnly())
			{
				*Local = Method;
				Local->bOverride = true;
			}
			continue;
		}
		AddOwner(Method.Name);
		API.Methods.Add(Method);
	}
}
}

bool FClingScriptDocument::ParentInterface(const UClass* Parent, FClingMethodInterface& Out, FString& Error)
{
	Out = {};
	TSet<const UClass*> Seen;
	while (const auto* BP = UClingScriptBlueprintFactory::InlineParent(Parent))
	{
		if (Seen.Contains(Parent))
		{
			Error = TEXT("A Script Blueprint cannot inherit from itself.");
			return false;
		}
		Seen.Add(Parent);
		FClingScriptDocument Published;
		if (BP->Status == BS_Error || !Parse(*BP, BP->MethodDocument, Published, Error))
		{
			Error = TEXT("Cannot read the published parent ") + BP->GetPathName() + TEXT(". ") + Error;
			return false;
		}
		auto Base = ClingScriptDocument::LocalInterface(Published, *BP);
		if (Out.AssetPath.IsEmpty()) Out = MoveTemp(Base);
		else ClingScriptDocument::AppendBase(Out, Base);
		Parent = BP->ParentClass;
	}
	return true;
}

namespace ClingScriptDocument
{
static FClingMethodInterface Interface(const FClingScriptDocument& Doc, const UClingScriptBlueprint& Asset)
{
	auto API = LocalInterface(Doc, Asset);
	FClingMethodInterface Base;
	FString Error;
	if (FClingScriptDocument::ParentInterface(Asset.ParentClass, Base, Error) && !Base.AssetPath.IsEmpty())
		AppendBase(API, Base);
	return API;
}

// A peer's field or public method can name a third script inside TSubclassOf.
// Follow only published constraints, never all the includes in a peer's draft.
static TArray<const UClingScriptBlueprint*> ClassConstraints(const FClingMethodInterface& API)
{
	TArray<const UClingScriptBlueprint*> Result;
	auto Require = [&](const UClingScriptBlueprint* Target)
	{
		if (Target && !API.Classes.ContainsByPredicate([&](const auto& C) { return C.AssetPath == Target->GetPathName(); }))
			Result.AddUnique(Target);
	};
	for (const auto& Method : API.Methods)
		for (const auto& Ref : Method.ScriptClassPaths)
			Require(FindObject<UClingScriptBlueprint>(nullptr, *Ref.Value));
	auto Add = [&](FName Category, const UObject* Object)
	{
		if (Category == UEdGraphSchema_K2::PC_Class)
			Require(UClingScriptBlueprintFactory::InlineParent(Cast<UClass>(Object)));
	};
	for (const auto& C : API.Classes)
	{
		if (!C.Fields.ContainsByPredicate([](const auto& F) { return F.Type.Contains(TEXT("TSubclassOf<")); })) continue;
		const auto* Owner = FindObject<UClingScriptBlueprint>(nullptr, *C.AssetPath);
		if (!Owner) continue;
		for (const auto& Variable : Owner->NewVariables)
		{
			const auto& Pin = Variable.VarType;
			Add(Pin.PinCategory, Pin.PinSubCategoryObject.Get());
			if (Pin.IsMap()) Add(Pin.PinValueType.TerminalCategory, Pin.PinValueType.TerminalSubCategoryObject.Get());
		}
	}
	return Result;
}

static FString EditorHeader(const FClingMethodInterface& API, FClingMethodInterface::EView View)
{
	const auto Peers = ClassConstraints(API);
	if (Peers.IsEmpty()) return API.Header(true, View);
	// Keep editor-only include paths out of the Worker preamble. A forward
	// declaration before each include also permits mutual class references.
	auto Projection = API;
	FString Forward, Headers;
	for (const auto* Peer : Peers)
	{
		Forward += TEXT("class ") + FClingScriptDocument::BaseName(Peer->GeneratedClass) + TEXT(";\n");
		Headers += TEXT("#include \"ScriptBlueprint") + Peer->GetOutermost()->GetName() + TEXT(".h\"\n");
	}
	Projection.Includes += TEXT("\n") + Forward + Headers;
	return Projection.Header(true, View);
}

static FString ExportHeader(const FClingMethodInterface& API, const UClingScriptBlueprint& Asset)
{
	const FString Package = Asset.GetOutermost()->GetName();
	if (Asset.HasAnyFlags(RF_Transient) || !Asset.IsAsset() || !Asset.ParentClass || !Package.StartsWith(TEXT("/Game/")) ||
		!FPackageName::IsValidLongPackageName(Package) || !ClingScriptMethodEditor::IsMemberName(Asset.GetName())) return {};
	const FString Relative = TEXT("ScriptBlueprint") + Package + TEXT(".h");
	const FString Path = FPaths::ProjectSavedDir() / TEXT("UECling/EditorDocuments") / Relative;
	const FString Header = EditorHeader(API, FClingMethodInterface::EView::Peer);
	FString Old;
	if (FFileHelper::LoadFileToString(Old, *Path) && Old.Equals(Header, ESearchCase::CaseSensitive)) return Relative;
	if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true) ||
		!FFileHelper::SaveStringToFile(Header, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		UE_LOG(LogTemp, Warning, TEXT("Could not generate the editor header %s"), *Relative);
		return {};
	}
	return Relative;
}

static void ExportInterface(const FClingScriptDocument& Doc, const UClingScriptBlueprint& Asset)
{
	if (!Asset.HasAnyFlags(RF_Transient)) ExportHeader(Interface(Doc, Asset), Asset);
}

static bool ResolveImports(const TMap<FString, FString>& Imports, FClingMethodProgram& Program,
	FString& Error, bool bExportHeaders)
{
	TArray<TPair<FString, FString>> Pending;
	for (const auto& Import : Imports) Pending.Emplace(Import.Key, Import.Value);
	auto Enqueue = [&](const FClingMethodInterface& API)
	{
		for (const auto* Target : ClassConstraints(API))
		{
			const FString Path = Target->GetPathName();
			if (Path == Program.Cpp.AssetPath ||
				Program.Parent.Classes.ContainsByPredicate([&](const auto& C) { return C.AssetPath == Path; })) continue;
			Pending.Emplace(FClingScriptDocument::BaseName(Target->GeneratedClass) + TEXT("*"), Path);
		}
	};
	Enqueue(Program.Parent);
	while (!Pending.IsEmpty())
	{
		const auto Import = Pending.Pop(EAllowShrinking::No);
		if (const auto* Existing = Program.Interfaces.Find(Import.Key))
		{
			if (Existing->AssetPath == Import.Value) continue;
			Error = TEXT("Conflicting Script Blueprint class constraints: ") + Existing->AssetPath + TEXT(" and ") + Import.Value;
			return false;
		}
		const auto* Peer = FindObject<UClingScriptBlueprint>(nullptr, *Import.Value);
		FClingScriptDocument Accepted;
		if (!Peer || !Peer->ParentClass || !FClingScriptDocument::Parse(*Peer, Peer->MethodDocument, Accepted, Error))
		{
			Error = TEXT("Cannot import the accepted interface of ") + Import.Value + TEXT(". ") + Error;
			return false;
		}
		const auto& API = Program.Interfaces.Add(Import.Key, Interface(Accepted, *Peer));
		if (bExportHeaders) ExportHeader(API, *Peer);
		Enqueue(API);
	}
	return true;
}

static bool MakeProgram(const FClingScriptDocument& Doc, const UClingScriptBlueprint& Asset, FClingMethodProgram& Program,
	TArray<FClingMethodSignature>& Functions, FString& Error, const UClass* NewParent = nullptr, bool bExportHeaders = true)
{
	Program.BaseClass = NewParent ? NewParent : Asset.ParentClass.Get();
	if (!Program.BaseClass) { Error = TEXT("Missing C++ parent."); return false; }
	Program.Cpp = FClingScriptDocument::CppClass(Asset, Doc, Program.BaseClass);
	// Component slots come from the tree, even when no K2 property has
	// been created yet. Never let a script declaration shadow the same name.
	for (const auto& F : Program.Cpp.Fields)
	{
		if (F.ComponentClassPath.IsEmpty()) continue;
		if (Doc.Members.ContainsByPredicate([&](const auto& M) { return M.Name.Equals(F.Name, ESearchCase::IgnoreCase); }))
		{
			Error = TEXT("The component tree already declares ") + F.Name + TEXT(". Use the component directly or rename it.");
			return false;
		}
	}
	Program.DeclaredName = Doc.DeclaredName;
	// Only expose signatures whose script arguments are known to this TU.
	auto Restrict = [&](FClingMethodInterface& API)
	{
		API.Methods.RemoveAll([&](const auto& Method)
		{
			return Method.Parameters.ContainsByPredicate([&](const auto& Param)
			{
				if (Param.ScriptPath.IsEmpty() || Param.ScriptPath == Asset.GetPathName()) return false;
				const FString* Imported = Doc.Imports.Find(Param.Type);
				return !Imported || *Imported != Param.ScriptPath;
			});
		});
	};
	if (!FClingScriptDocument::ParentInterface(NewParent ? NewParent : Asset.ParentClass.Get(), Program.Parent, Error))
		return false;
	if (!Program.Parent.AssetPath.IsEmpty())
	{
		for (const auto& Member : Doc.Members)
		{
			const FName Name(*Member.Name);
			if (Member.bOverride)
			{
				const auto* Base = Program.Parent.Methods.FindByPredicate([&](const auto& M)
					{ return M.Name.Equals(Member.Name, ESearchCase::CaseSensitive); });
				if (!Base || Base->IsCppOnly() || !Member.Type.Equals(Base->Type, ESearchCase::CaseSensitive) || Member.bPure != Base->bPure ||
					Member.bConst != Base->bConst || Member.Parameters.Num() != Base->Parameters.Num() ||
					!Member.ScriptClassPaths.OrderIndependentCompareEqual(Base->ScriptClassPaths))
				{
					Error = TEXT("Override must match the inherited signature of ") + Member.Name;
					return false;
				}
				for (int32 I = 0; I < Member.Parameters.Num(); ++I)
				{
					const auto& P = Member.Parameters[I];
					const auto& B = Base->Parameters[I];
					if (!P.Name.Equals(B.Name, ESearchCase::CaseSensitive) || !P.Type.Equals(B.Type, ESearchCase::CaseSensitive) ||
						P.Mode != B.Mode || P.ScriptPath != B.ScriptPath ||
						(!P.Default.IsEmpty() && !P.Default.Equals(B.Default, ESearchCase::CaseSensitive)))
					{
						Error = TEXT("Override parameter must match ") + Base->Name + TEXT(".") + B.Name;
						return false;
					}
				}
				continue;
			}
			if (Member.bCppVirtual && Program.Parent.Methods.ContainsByPredicate([&](const auto& Base)
				{ return Base.bCppVirtual && Base.Name.Equals(Member.Name, ESearchCase::CaseSensitive); }))
			{
				if (!Member.bCppOverride)
				{
					Error = TEXT("Use override for the inherited C++ virtual method ") + Member.Name;
					return false;
				}
				continue; // Clang verifies const, argument types, final and return covariance.
			}
			if (Name == TEXT("Super") ||
				Program.Parent.Fields.ContainsByPredicate([&](const auto& F) { return Name == FName(*F.Key); }) ||
				Program.Parent.Methods.ContainsByPredicate([&](const auto& M) { return Name == FName(*M.Name); }))
			{
				Error = TEXT("Cannot hide an inherited Script Blueprint member: ") + Member.Name;
				return false;
			}
		}
		Restrict(Program.Parent);
	}
	if (!ResolveImports(Doc.Imports, Program, Error, bExportHeaders)) return false;
	for (auto& Pair : Program.Interfaces) Restrict(Pair.Value);
	Program.Includes = Doc.ModulePrefix + Doc.Includes;
	// Preserve the published layout even when the user reorders the text.
	for (const auto& Var : Asset.NewVariables)
	{
		const FClingScriptDocument::FMember* Field = Doc.Find(Var.VarName.ToString());
		Program.Fields.Emplace(Field->Name, Field->Type);
	}

	for (const FClingScriptDocument::FMember& Member : Doc.Members)
	{
		if (Member.bMethod)
		{
			auto& Method = Program.Methods.Emplace_GetRef(Member, Doc.Content(Member), Member.Line);
			Method.DeclarationLine = Member.DeclarationLine;
			if (Member.bOverride)
			{
				const auto* Base = Program.Parent.Methods.FindByPredicate([&](const auto& M) { return M.Name == Member.Name; });
				if (!Base)
				{
					Error = TEXT("Missing inherited interface for override ") + Member.Name;
					return false;
				}
				static_cast<FClingMethodSignature&>(Method) = *Base;
				Method.bOverride = true;
			}
			if (!Method.IsCppOnly()) Functions.Add(Method);
		}
		else if (!Member.bCppField && !Program.Fields.ContainsByPredicate([&](const auto& Pair) { return Pair.Key == Member.Name; }))
		{
			Program.Fields.Emplace(Member.Name, Member.Type);
		}
	}
	return true;
}

// A local receipt identifies source this user already compiled in this project.
// No binary or callable address is trusted across Editor processes. Recompiling
// also revalidates transitive #includes with the active engine and toolchain.
static FString Receipt(const UClingScriptBlueprint& Asset)
{
	if (Asset.HasAnyFlags(RF_Transient) || !Asset.IsAsset() || Asset.MethodDocument.IsEmpty() || !Asset.MethodRevision.IsValid()) return {};
	const FString Input = Asset.GetPathName() + TEXT("\n") + Asset.MethodRevision.ToString() + TEXT("\n") + Asset.MethodDocument;
	const auto Digest = FBlake3::HashBuffer(*Input, uint64(Input.Len()) * sizeof(TCHAR));
	return FPaths::ProjectSavedDir() / TEXT("UECling/ScriptBlueprint/Accepted") / (LexToString(Digest) + TEXT(".txt"));
}

static void Remember(const UClingScriptBlueprint& Asset)
{
	const FString Path = Receipt(Asset);
	if (Path.IsEmpty() || IFileManager::Get().FileExists(*Path)) return;
	if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true) ||
		!FFileHelper::SaveStringToFile(Asset.GetPathName(), *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		UE_LOG(LogTemp, Warning, TEXT("Could not remember the accepted Script Blueprint %s for next session."), *Asset.GetPathName());
	}
}

static bool CanReparent(const UClingScriptBlueprint& Asset, UClass* Parent)
{
#if ENGINE_MAJOR_VERSION > 5 || ENGINE_MINOR_VERSION >= 9
	// UE 5.9's preflight rebuilds a Blueprintable-only class picker. Keep
	// it for normal BP targets. Only native C++ bases outside K2's whitelist
	// need the explicit family checks also used on 5.8.
	if (!Parent->IsNative() || FKismetEditorUtilities::CanCreateBlueprintOfClass(Parent))
		return UBlueprintEditorLibrary::CanReparentBlueprint(&Asset, Parent);
#endif
	if (Parent->GetPackage() == GetTransientPackage() ||
		(Parent->HasAnyFlags(RF_Transient) && !Parent->IsNative()) ||
		Parent->IsChildOf<AActor>() != Asset.ParentClass->IsChildOf<AActor>() ||
		Parent->IsChildOf<ALevelScriptActor>() != Asset.ParentClass->IsChildOf<ALevelScriptActor>() ||
		(Parent->IsChildOf<ALevelScriptActor>() && !Parent->IsNative())) return false;
	TSet<const UClass*> Allowed, Denied;
	Asset.GetReparentingRules(Allowed, Denied);
	FModuleManager::LoadModuleChecked<IKismetCompilerInterface>(TEXT("KismetCompiler"))
		.GetSubclassesWithDifferingBlueprintTypes(Asset.ParentClass, Denied);
	for (const UClass* Type : Denied)
		if (Type && Parent->IsChildOf(Type)) return false;
	for (const UClass* Type : Allowed)
		if (Type && Parent->IsChildOf(Type)) return true;
	return Allowed.IsEmpty();
}

static bool Linked(const UClingScriptBlueprint& Asset)
{
	auto* Class = Cast<UClingScriptBlueprintGeneratedClass>(Asset.GeneratedClass);
	const auto Layout = Asset.CompilationLayout();
	return Layout && Class && Class->UsesLayout(*Layout) && !FClingScriptDocument::ComponentFieldsChanged(Asset);
}

static bool EnsureParent(const UClass* Type, FString& Error)
{
	auto* BP = UClingScriptBlueprintFactory::InlineParent(Type);
	if (!BP || Linked(*BP)) return true;
	if (FClingScriptDocument::RestoreAccepted(*BP, Error)) return true;
	// An empty, freshly created middle class has no receipt yet. It can
	// contribute a real C++ base without executing any draft or user code.
	FClingScriptDocument Empty;
	FString Detail;
	if (!BP->bHasMethodDraft && BP->MethodDocument == FClingScriptDocument::EmptyClass(*BP) &&
		FClingScriptDocument::Parse(*BP, BP->MethodDocument, Empty, Detail) && Empty.Members.IsEmpty())
		return FClingScriptDocument::Compile(*BP, Error);
	if (Error.IsEmpty()) Error = TEXT("Compile the Script Blueprint parent first: ") + BP->GetPathName();
	return false;
}

// Only traverse the already loaded, previously compiled script descendants.
// RestoreAccepted reads their accepted documents and never publishes a draft.
static void RefreshChildren(UClingScriptBlueprint& Asset)
{
	if (!Asset.GeneratedClass) return;
	TArray<UClass*> Classes;
	GetDerivedClasses(Asset.GeneratedClass, Classes, false);
	TArray<TStrongObjectPtr<UClingScriptBlueprint>> Children;
	for (const auto* Child : Classes)
	{
		auto* BP = UClingScriptBlueprintFactory::InlineParent(Child);
		if (BP && BP->HasCompiledMethod() && !BP->bBeingCompiled && !Linked(*BP)) Children.Emplace(BP);
	}
	for (const auto& Child : Children)
	{
		FString Detail;
		if (!FClingScriptDocument::RestoreAccepted(*Child, Detail))
		{
			UE_LOG(LogTemp, Warning, TEXT("Script Blueprint %s requires recompilation after a parent change. %s"),
				*Child->GetPathName(), *Detail);
		}
		else RefreshChildren(*Child);
	}
}

// K2 can rename a conflicting child variable or graph while adding a parent
// member. It cannot also rewrite the child's saved C++ document. Check before
// graph edits, including unsaved classes and the registry of unopened assets.
static bool CheckChildren(UClingScriptBlueprint& Asset, const FClingScriptDocument& Doc, const FClingCppClass& Cpp, FString& Error)
{
	if (!Asset.GeneratedClass) return true;
	TSet<FName> Added;
	// A tree edit can introduce a public member without touching the source.
	// K2 can already have created this property by the time Compile is pressed.
	const auto Previous = Asset.CompilationLayout();
	for (const auto& Field : Cpp.Fields)
	{
		if (Field.ComponentClassPath.IsEmpty()) continue;
		const FName Name(*Field.Name);
		if (!Previous || !Previous->Fields.ContainsByPredicate([&](const auto& Slot) { return Slot.Name == Name; }))
			Added.Add(Name);
	}
	if (Added.IsEmpty() && Doc.Text.Equals(Asset.MethodDocument, ESearchCase::CaseSensitive)) return true;
	for (const auto& Member : Doc.Members)
	{
		const FName Name(*Member.Name);
		if ((!Member.bMethod || Member.HasCallFrame()) && !FindFProperty<FProperty>(Asset.GeneratedClass, Name) &&
			!Asset.GeneratedClass->FindFunctionByName(Name)) Added.Add(Name);
	}
	if (Added.IsEmpty()) return true;
	for (FName Known : FClingScriptCatalog::DeclaredNames(Asset.PublishedScriptAPI)) Added.Remove(Known);
	if (Added.IsEmpty()) return true;
	auto Check = [&](const FString& Path, const FString& Metadata, const UClass* Class)
	{
		const auto Names = FClingScriptCatalog::DeclaredNames(Metadata);
		for (FName Name : Added)
		{
			if (Names.Contains(Name) || (Class && (FindFProperty<FProperty>(Class, Name, EFieldIterationFlags::None) ||
				Class->FindFunctionByName(Name, EIncludeSuperFlag::ExcludeSuper))))
			{
				Error = FString::Printf(TEXT("Cannot add %s: child Script Blueprint %s already declares it."),
					*Name.ToString(), *Path);
				return false;
			}
		}
		return true;
	};
	TArray<FTopLevelAssetPath> Pending{Asset.GeneratedClass->GetClassPathName()};
	TArray<UClass*> Loaded;
	GetDerivedClasses(Asset.GeneratedClass, Loaded, true);
	for (const UClass* Class : Loaded)
	{
		const auto* Child = UClingScriptBlueprintFactory::InlineParent(Class);
		if (!Child) continue;
		if (!Check(Child->GetPathName(), Child->PublishedScriptAPI, Class)) return false;
		// An unsaved reparent can move a whole unopened branch.
		Pending.Add(Class->GetClassPathName());
	}
	if (!Asset.IsAsset() || Asset.HasAnyFlags(RF_Transient)) return true;

	// The generic Blueprint lookup requests live tags from every in-memory
	// asset for each parent. Index only saved script edges once. The live
	// hierarchy above takes precedence over stale parent tags on disk.
	FARFilter Filter;
	Filter.ClassPaths.Add(UClingScriptBlueprint::StaticClass()->GetClassPathName());
	Filter.bIncludeOnlyOnDiskAssets = true;
	TArray<FAssetData> Assets;
	FAssetRegistryModule::GetRegistry().GetAssets(Filter, Assets);
	auto ClassPath = [](const FAssetData& Data, FName Tag)
	{
		return Data.GetTagValueRef<FAssetRegistryExportPath>(Tag).ToTopLevelAssetPath();
	};
	TMap<FTopLevelAssetPath, TArray<int32>> Children;
	for (int32 Index = 0; Index < Assets.Num(); ++Index)
	{
		const auto Parent = ClassPath(Assets[Index], FBlueprintTags::ParentClassPath);
		if (!Parent.IsNull()) Children.FindOrAdd(Parent).Add(Index);
	}
	while (!Pending.IsEmpty())
	{
		// Consume each edge once, even when stale registry entries form a cycle.
		TArray<int32> Branch;
		if (!Children.RemoveAndCopyValue(Pending.Pop(EAllowShrinking::No), Branch)) continue;
		for (int32 Index : Branch)
		{
			const FAssetData& Data = Assets[Index];
			if (Data.IsAssetLoaded() || !UClingScriptBlueprintFactory::IsScriptParentAsset(Data)) continue;
			FString Metadata;
			if (Data.GetTagValue(GET_MEMBER_NAME_CHECKED(UClingScriptBlueprint, PublishedScriptAPI), Metadata) &&
				!Check(Data.GetObjectPathString(), Metadata, nullptr)) return false;
			const auto Generated = ClassPath(Data, FBlueprintTags::GeneratedClassPath);
			if (!Generated.IsNull()) Pending.Add(Generated);
		}
	}
	return true;
}

// K2 has already reinstanced loaded descendants by the time script literals
// are written. Record which CDOs still inherit the old value at each edge.
// Stop at an override, even if a grandchild happens to equal the old root.
using FInheritedDefaults = TMap<TWeakObjectPtr<UObject>, TArray<FName>>;
static void CollectInheritedDefaults(UClass* Parent, FProperty* Field, FInheritedDefaults& Out)
{
	TArray<UClass*> Children;
	GetDerivedClasses(Parent, Children, false);
	for (UClass* Child : Children)
	{
		const auto* BP = Cast<UBlueprint>(Child->ClassGeneratedBy);
		if (!BP || BP->GeneratedClass != Child || Child->HasAnyClassFlags(CLASS_NewerVersionExists)) continue;
		UObject* Defaults = Child->GetDefaultObject(false);
		if (!Defaults || Defaults->HasAnyFlags(RF_NeedLoad | RF_NeedPostLoad) ||
			!Field->Identical_InContainer(Parent->GetDefaultObject(), Defaults)) continue;
		Out.FindOrAdd(Defaults).Add(Field->GetFName());
		CollectInheritedDefaults(Child, Field, Out);
	}
}

static void ApplyInheritedDefaults(UClass* Base, const FInheritedDefaults& Changes)
{
	for (const auto& Pair : Changes)
	{
		UObject* CDO = Pair.Key.Get();
		if (!CDO || !CDO->IsA(Base) || CDO->GetClass()->GetDefaultObject(false) != CDO) continue;
		CDO->Modify(false);
		for (FName Name : Pair.Value)
		{
			FProperty* Field = FindFProperty<FProperty>(Base, Name);
			if (Field && Field->GetOwnerClass() == Base)
				Field->CopyCompleteValue_InContainer(CDO, Base->GetDefaultObject());
		}
	}
}
}

void FClingScriptDocument::RefreshEditorImports() const
{
	// A new workstation can have just the assets, or a previous editor's
	// completion headers. Refresh direct imports and their class constraints.
	if (Imports.IsEmpty()) return;
	FClingMethodProgram Program;
	FString Ignored;
	ClingScriptDocument::ResolveImports(Imports, Program, Ignored, true);
}

FString FClingScriptDocument::EditorParent(const UClass* Parent)
{
	const auto* BP = UClingScriptBlueprintFactory::InlineParent(Parent);
	FClingMethodInterface API;
	FString Error;
	if (!BP || !ParentInterface(Parent, API, Error)) return {};
	API.Type = BaseName(Parent);
	// Share the normal editor header with explicit imports. This also covers
	// an asset opened on a machine that hasn't compiled its parent yet.
	const FString Path = ClingScriptDocument::ExportHeader(API, *BP);
	if (!Path.IsEmpty()) return TEXT("#include \"") + Path + TEXT("\"\n");
	return ClingScriptDocument::EditorHeader(API, FClingMethodInterface::EView::EditorBase);
}

static bool HasAcceptedScript(const UClingScriptBlueprint& Asset)
{
	if (!Asset.bNativeMethod || !Asset.GeneratedClass || Asset.Status == BS_Error ||
		FParse::Param(FCommandLine::Get(), TEXT("NoClingMethodRestore"))) return false;
	if (Asset.HasCompiledMethod()) return true;
	const FString Path = ClingScriptDocument::Receipt(Asset);
	FString Accepted;
	return !Path.IsEmpty() && FFileHelper::LoadFileToString(Accepted, *Path) && Accepted == Asset.GetPathName();
}

static bool ValidateDispatchers(const UClingScriptBlueprint& Asset, const FClingScriptDocument& Doc,
	const FClingMethodBinding& Binding, FString& Error)
{
	if (Doc.Delegates.IsEmpty()) return true;
	for (const auto& Field : Doc.Members)
	{
		if (Field.bMethod || Field.bCppField) continue;
		const auto* Dispatcher = Doc.FindDelegate(Field.Type);
		if (Dispatcher && !Dispatcher->Validate(Asset, FName(*Field.Name), Binding, Error)) return false;
	}
	return true;
}

static bool ReadAcceptedProgram(UClingScriptBlueprint& Asset, FClingScriptDocument& Doc,
	FClingMethodProgram& Program, FString& Error)
{
	TArray<FClingMethodSignature> Functions;
	if (!FClingScriptDocument::Parse(Asset, Asset.MethodDocument, Doc, Error) ||
		!ClingScriptDocument::MakeProgram(Doc, Asset, Program, Functions, Error)) return false;
	Program.bRestoreAccepted = true;
	return true;
}

bool FClingScriptDocument::BeginAcceptedRestore(UClingScriptBlueprint& Asset, TUniquePtr<FClingMethodBuild>& Build, FString& Error)
{
	check(IsInGameThread() && !Build);
	Error.Reset();
	if (Asset.HasCompiledMethod() || !HasAcceptedScript(Asset) || !Asset.CanCompileMethods(Error)) return false;
	// A background request never compiles an empty parent or opens another asset.
	const auto* Parent = UClingScriptBlueprintFactory::InlineParent(Asset.ParentClass);
	if (Parent && !ClingScriptDocument::Linked(*Parent)) return false;
	FClingScriptDocument Doc;
	FClingMethodProgram Program;
	FClingMethodSource Source;
	if (!ReadAcceptedProgram(Asset, Doc, Program, Error) || !Asset.GenerateMethodSource(Program, Source, Error))
		return false;
	// An unaccepted map asset must not appear as a compile in the timeline.
	Build = MakeUnique<FClingMethodBuild>(Asset.GetPathName());
	Build->Launch(MoveTemp(Source));
	return true;
}

bool FClingScriptDocument::RestoreAccepted(UClingScriptBlueprint& Asset, FString& Error, FClingMethodBuild* Prepared)
{
	check(IsInGameThread());
	Error.Reset();
	if (ClingScriptDocument::Linked(Asset)) return true;
	static TSet<const UClingScriptBlueprint*> Restoring;
	if (Restoring.Contains(&Asset)) return false;
	Restoring.Add(&Asset);
	ON_SCOPE_EXIT { Restoring.Remove(&Asset); };
	if (!HasAcceptedScript(Asset)) return false;
	if (!ClingScriptDocument::EnsureParent(Asset.ParentClass, Error)) return false;
	// Restore only accepted text. Re-link Kismet without saving if the
	// constructor has not been installed in this process yet.
	FClingScriptDocument Doc;
	FClingMethodProgram Program;
	if (!ReadAcceptedProgram(Asset, Doc, Program, Error)) return false;
	FClingMethodBinding Candidate;
	if (!Asset.PrepareMethods(Program, Candidate, Error, Prepared ? &Prepared->Trace : nullptr, Prepared)) return false;
	Candidate.Revision = Asset.MethodRevision;
	TGuardValue<TSharedPtr<const FClingScriptClassLayout>> Stage(Asset.PendingLayout, Candidate.Layout);
	const auto* Generated = Cast<UClingScriptBlueprintGeneratedClass>(Asset.GeneratedClass);
	if (Candidate.Layout && (!Generated || !Generated->UsesLayout(*Candidate.Layout)))
	{
		FKismetEditorUtilities::CompileBlueprint(&Asset, EBlueprintCompileOptions::SkipSave);
	}
	if (!ValidateDispatchers(Asset, Doc, Candidate, Error) || !Asset.PublishMethods(MoveTemp(Candidate), Error)) return false;
	ClingScriptDocument::ExportInterface(Doc, Asset);
	UE_LOG(LogTemp, Display, TEXT("Restored Script Blueprint methods for %s"), *Asset.GetPathName());
	// Bind this class before walking its imports. A -> B -> A therefore
	// terminates at the already published A. Never compile an imported draft.

	for (const auto& Pair : Doc.Imports)
	{
		TStrongObjectPtr<UClingScriptBlueprint> Peer(FindObject<UClingScriptBlueprint>(nullptr, *Pair.Value));
		if (!Peer || Peer->HasCompiledMethod()) continue;
		FString Detail;
		if (!RestoreAccepted(*Peer, Detail) && !Detail.IsEmpty())
			UE_LOG(LogTemp, Warning, TEXT("Script Blueprint dependency %s: %s"), *Pair.Value, *Detail);
	}
	return true;
}

void FClingScriptDocument::BeforePlay(bool)
{
	TArray<TStrongObjectPtr<UClingScriptBlueprint>> Pending;
	for (TObjectIterator<UClingScriptBlueprint> It; It; ++It)
	{
		if (It->bNativeMethod && !It->HasCompiledMethod() && It->IsAsset() && !It->HasAnyFlags(RF_NeedLoad | RF_NeedPostLoad))
			Pending.Emplace(*It);
	}
	// Opt-in experiment. Never load an asset to fill a group. Only sibling
	// scripts on the same native base with identical native inputs qualify.
	// Restore groups before dependent assets can request them recursively.
	TSet<FString> Handled;
	if (Pending.Num() > 1 && FParse::Param(FCommandLine::Get(), TEXT("UEClingBatchScriptDLLs")))
	{
		TMap<FString, TArray<FClingMethodSource>> Groups;
		TMap<FString, UClingScriptBlueprint*> ByPath;
		for (const auto& Asset : Pending)
		{
			if (!Asset->ParentClass || !Asset->ParentClass->HasAnyClassFlags(CLASS_Native) ||
				!HasAcceptedScript(*Asset)) continue;
			FString Why;
			FClingScriptDocument Doc;
			FClingMethodProgram Program;
			TArray<FClingMethodSignature> Functions;
			if (!Parse(*Asset, Asset->MethodDocument, Doc, Why) || !Doc.Imports.IsEmpty() ||
				!ClingScriptDocument::MakeProgram(Doc, *Asset, Program, Functions, Why) ||
				!Program.Parent.AssetPath.IsEmpty() || !Program.Interfaces.IsEmpty()) continue;
			Program.bRestoreAccepted = true;
			FClingMethodSource Source;
			if (!Asset->GenerateMethodSource(Program, Source, Why) ||
				Source.CacheOwner.IsEmpty() || Source.Classes.Num() != 1) continue;
			ByPath.Add(Source.CacheOwner, Asset.Get());
			const FString Id = Asset->ParentClass->GetPathName() + TEXT("\n") + Source.NativeIncludes;
			Groups.FindOrAdd(Id).Add(MoveTemp(Source));
		}
		for (auto& Group : Groups)
		{
			Group.Value.Sort([](const auto& L, const auto& R) { return L.CacheOwner < R.CacheOwner; });
			for (int32 Base = 0; Base + 1 < Group.Value.Num(); Base += 8)
			{
				TArray<FClingMethodSource> Batch;
				for (int32 I = Base; I < FMath::Min(Base + 8, Group.Value.Num()); ++I)
					Batch.Add(MoveTemp(Group.Value[I]));
				TMap<FString, TUniquePtr<FClingMethodBuild>> Results;
				FString Error;
				if (!FClingMethodBuild::PrepareGroup(MoveTemp(Batch), Results, Error))
				{
					UE_LOG(LogTemp, Display, TEXT("UECling SBP group fallback to individual restore. %s"), *Error.Left(400));
					continue;
				}
				for (auto& Result : Results)
				{
					Handled.Add(Result.Key);
					const bool bOK = RestoreAccepted(*ByPath.FindChecked(Result.Key), Error, Result.Value.Get());
					Result.Value->Trace.Finish(bOK ? TEXT("complete") : TEXT("failed"));
					if (!bOK)
						UE_LOG(LogTemp, Warning, TEXT("Script Blueprint group binding failed for %s: %s"), *Result.Key, *Error);
				}
			}
		}
	}
	for (const auto& Asset : Pending)
	{
		if (!Handled.IsEmpty() && Handled.Contains(Asset->GetPathName())) continue;
		FString Error;
		if (!RestoreAccepted(*Asset, Error) && !Error.IsEmpty())
			UE_LOG(LogTemp, Warning, TEXT("Script Blueprint restore failed for %s: %s"), *Asset->GetPathName(), *Error);
	}
}

void FClingScriptDocument::DisconnectUndo()
{
	ClingScriptDocument::StructureUndo.Reset();
}

bool FClingScriptDocument::Reparent(UClingScriptBlueprint& Asset, UClass* Parent, FString& Error)
{
	Error.Reset();
	if (!Asset.CanCompileMethods(Error)) return false;
	UClass* Previous = Asset.ParentClass;
	const bool bInline = Asset.bNativeMethod;
	if (!GEditor || GEditor->PlayWorld || Asset.bBeingCompiled || !Previous || !Asset.GeneratedClass ||
		Asset.GeneratedClass->GetSuperClass() != Previous || Asset.Status == BS_Error ||
		bInline != Asset.NativeScriptHeader.IsEmpty())
	{
		Error = TEXT("Stop play and make sure the current Script Blueprint compiles before changing its parent.");
		return false;
	}
	if (Parent == Previous) return true;
	if (Parent && Parent->IsChildOf(Asset.GeneratedClass))
	{
		Error = TEXT("A Script Blueprint cannot use itself or one of its descendants as a parent.");
		return false;
	}
	FString Header;
	if (!UClingScriptBlueprintFactory::IsSupportedParent(Parent) ||
		FCString::Strcmp(Previous->GetPrefixCPP(), Parent->GetPrefixCPP()) ||
		Previous->IsChildOf<UActorComponent>() != Parent->IsChildOf<UActorComponent>() ||
		!ClingScriptDocument::CanReparent(Asset, Parent) ||
		!UClingScriptBlueprintFactory::ResolveNativeHeader(*Parent, Header) || bInline != Header.IsEmpty())
	{
		Error = bInline ? TEXT("Choose a compatible native base or an inline Script Blueprint of the same kind.")
			: TEXT("Choose a compatible, built C++ script parent with a project header.");
		return false;
	}

	// Both documents can contain comments or string literals naming the old
	// parent. Change the exact base token and leave unfinished method bodies alone.
	FClingScriptDocument Accepted, Draft;
	const FString NewBase = BaseName(Parent);
	auto Prepare = [&](const FString& Source, FClingScriptDocument& Doc)
	{
		if (!Parse(Asset, Source, Doc, Error)) return false;
		for (const FMember& M : Doc.Members)
		{
			const FName Name(*M.Name);
			if (FindFProperty<FProperty>(Parent, Name) || Parent->FindFunctionByName(Name))
			{
				Error = TEXT("The new parent already declares ") + M.Name + TEXT(". Choose another parent or resolve the conflict first.");
				return false;
			}
		}
		Doc.Text = Source.Left(Doc.ParentBegin) + NewBase + Source.Mid(Doc.ParentEnd);
		return true;
	};
	if (bInline && ((!Asset.MethodDocument.IsEmpty() && !Prepare(Asset.MethodDocument, Accepted)) ||
		(Asset.bHasMethodDraft && !Prepare(Asset.MethodDraft, Draft)))) return false;
	for (const auto& Var : Asset.NewVariables)
	{
		if (FindFProperty<FProperty>(Parent, Var.VarName) || Parent->FindFunctionByName(Var.VarName))
		{
			Error = TEXT("The new parent already declares ") + Var.VarName.ToString();
			return false;
		}
	}
	if (Asset.SimpleConstructionScript)
	{
		for (const USCS_Node* Node : Asset.SimpleConstructionScript->GetAllNodes())
		{
			if (Node && (FindFProperty<FProperty>(Parent, Node->GetVariableName()) || Parent->FindFunctionByName(Node->GetVariableName())))
			{
				Error = TEXT("The new parent conflicts with component ") + Node->GetVariableName().ToString();
				return false;
			}
		}
	}
	// Rebind against the proposed public API before touching the live Blueprint.
	// Extract bodies from the original text so a change in base name length
	// cannot shift any source ranges. Unpublished drafts stay unpublished.
	if (bInline && !ClingScriptDocument::EnsureParent(Parent, Error)) return false;
	const bool bRebind = bInline && !Asset.MethodDocument.IsEmpty();
	FClingMethodBinding Candidate;
	if (bRebind)
	{
		if (!Asset.HasCompiledMethod() && Accepted.Members.ContainsByPredicate([](const FMember& M) { return M.bMethod; }))
		{
			Error = TEXT("Compile this Script Blueprint locally before changing its script parent.");
			return false;
		}
		FClingScriptDocument Original;
		FClingMethodProgram Program;
		TArray<FClingMethodSignature> Functions;
		if (!Parse(Asset, Asset.MethodDocument, Original, Error) ||
			!ClingScriptDocument::MakeProgram(Original, Asset, Program, Functions, Error, Parent) ||
			!Asset.PrepareMethods(Program, Candidate, Error)) return false;
		Candidate.Revision = FGuid::NewGuid();
	}
	const FGuid NewRevision = Candidate.Revision;
	const FString OldDocument = Asset.MethodDocument;
	const FString OldDraft = Asset.MethodDraft;
	const FString OldHeader = Asset.NativeScriptHeader;
	FScopedTransaction Edit(ClingScriptDocument::EditContext(true), INVTEXT("Reparent Script Blueprint"), &Asset);
	Asset.Modify();
	if (Asset.SimpleConstructionScript)
	{
		Asset.SimpleConstructionScript->Modify();
		for (USCS_Node* Node : Asset.SimpleConstructionScript->GetAllNodes())
			if (Node) Node->Modify();
	}
	if (bInline)
	{
		if (!OldDocument.IsEmpty()) Asset.MethodDocument = Accepted.Text;
		if (Asset.bHasMethodDraft) Asset.MethodDraft = Draft.Text;
	}
	else Asset.NativeScriptHeader = Header;
	TGuardValue<TSharedPtr<const FClingScriptClassLayout>> Stage(Asset.PendingLayout, Candidate.Layout);
	FClingScriptInstanceState Preserve(bRebind ? Asset.GeneratedClass.Get() : nullptr);
	UBlueprintEditorLibrary::ReparentBlueprint(&Asset, Parent);
	// UE builds two parallel class hierarchies. A derived SKEL class extends
	// the parent's SKEL class when it exists, not its runtime generated class.
	const UClass* ParentSkeleton = FBlueprintEditorUtils::GetSkeletonClass(Parent);
	if (Asset.Status == BS_Error || Asset.ParentClass != Parent || !Asset.GeneratedClass ||
		Asset.GeneratedClass->GetSuperClass() != Parent || !Asset.SkeletonGeneratedClass ||
		Asset.SkeletonGeneratedClass->GetSuperClass() != (ParentSkeleton ? ParentSkeleton : Parent) ||
		(bRebind && (!ValidateDispatchers(Asset, Accepted, Candidate, Error) || !Asset.PublishMethods(MoveTemp(Candidate), Error))))
	{
		Asset.PendingLayout.Reset();
		Asset.MethodDocument = OldDocument;
		Asset.MethodDraft = OldDraft;
		Asset.NativeScriptHeader = OldHeader;
		if (Asset.ParentClass != Previous) UBlueprintEditorLibrary::ReparentBlueprint(&Asset, Previous);
		Edit.Cancel();
		if (Error.IsEmpty()) Error = TEXT("Blueprint reparenting failed. See the Blueprint compiler log.");
		return false;
	}
	if (bRebind)
	{
		Asset.MethodRevision = NewRevision;
		Asset.PublishedScriptAPI = FClingScriptCatalog::Describe(ClingScriptDocument::Interface(Accepted, Asset));
		FClingScriptCatalog::Invalidate();
		ClingScriptDocument::RefreshChildren(Asset);
	}
	if (bInline && !OldDocument.IsEmpty() && Asset.HasCompiledMethod())
	{
		ClingScriptDocument::ExportInterface(Accepted, Asset);
		ClingScriptDocument::Remember(Asset);
	}
	Asset.MarkPackageDirty();
	return true;
}

FString FClingScriptDocument::DescribeAccepted(const UClingScriptBlueprint& Asset)
{
	if (!Asset.bNativeMethod || !Asset.ParentClass || Asset.MethodDocument.IsEmpty()) return {};
	if (!Asset.PublishedScriptAPI.IsEmpty()) return Asset.PublishedScriptAPI;
	// Compatibility for loaded assets saved before the registry tag was introduced.
	FClingScriptDocument Accepted;
	FString Error;
	return Parse(Asset, Asset.MethodDocument, Accepted, Error)
		? FClingScriptCatalog::Describe(ClingScriptDocument::Interface(Accepted, Asset)) : FString();
}

bool FClingScriptDocument::PreviewWorker(const UClingScriptBlueprint& Asset, FClingMethodSource& Out, FString& Error) const
{
	FClingMethodProgram Program;
	TArray<FClingMethodSignature> Functions;
	if (!ClingScriptDocument::MakeProgram(*this, Asset, Program, Functions, Error, nullptr, false)) return false;
	return Asset.GenerateMethodSource(Program, Out, Error);
}

ClingScriptCompileEvents::FFinished& ClingScriptCompileEvents::OnFinished()
{
	static FFinished Finished;
	return Finished;
}

bool FClingScriptDocument::Compile(UClingScriptBlueprint& Asset, FString& Error, FClingMethodBuild* Build)
{
	TUniquePtr<FClingMethodBuild> Local;
	if (!Build) Local = MakeUnique<FClingMethodBuild>(Asset.GetPathName());
	auto& Trace = Build ? Build->Trace : Local->Trace;
	bool bQueued = false;
	bool bSucceeded = false;
	ON_SCOPE_EXIT
	{
		// The first half of an asynchronous compile only queues the Worker.
		if (!bQueued)
			ClingScriptCompileEvents::OnFinished().Broadcast(&Asset, bSucceeded, Trace.GetId());
	};
	if (!Build || !Build->HasStarted())
		ClingCompileTimeline::ScriptStarted(Asset.GetPathName(), Trace.GetDirectory());
	Trace.Step(Build && Build->HasStarted() ? TEXT("Revalidate inputs") : TEXT("Parse and validate"));
	if (!Asset.CanCompileMethods(Error)) return false;
	FClingScriptDocument Doc;
	if (!Asset.bNativeMethod || !Parse(Asset, Read(Asset), Doc, Error) ||
		!ClingScriptDocument::EnsureParent(Asset.ParentClass, Error)) return false;

	FClingMethodProgram Program;
	TArray<FClingMethodSignature> Functions;
	if (!ClingScriptDocument::MakeProgram(Doc, Asset, Program, Functions, Error)) return false;
	const int32 ExistingCount = Asset.NewVariables.Num();
	if (!ClingScriptDocument::CheckChildren(Asset, Doc, Program.Cpp, Error)) return false;

	bool bChangesGraphs = false;
	if (!ClingScriptMethodEditor::CheckGraphs(Asset, Functions, Error, &bChangesGraphs)) return false;

	// No graph, GUID, CDO or entry changes if C++ compilation/linking fails.
	if (Build && !Build->HasStarted())
	{
		Trace.Step(TEXT("Generate Worker source"));
		FClingMethodSource Source;
		if (!Asset.GenerateMethodSource(Program, Source, Error)) return false;
		Build->Launch(MoveTemp(Source));
		bQueued = true;
		return true;
	}
	FClingMethodBinding Candidate;
	if (!Asset.PrepareMethods(Program, Candidate, Error, &Trace, Build && Build->HasStarted() ? Build : nullptr)) return false;
	Trace.Step(TEXT("Apply class and fields"));

	const auto* ExistingClass = Cast<UClingScriptBlueprintGeneratedClass>(Asset.GeneratedClass);
	const bool bLayoutChange = Candidate.Layout && (!ExistingClass || !ExistingClass->UsesLayout(*Candidate.Layout));
	TGuardValue<TSharedPtr<const FClingScriptClassLayout>> Stage(Asset.PendingLayout, Candidate.Layout);
	const bool bWasAbstract = Asset.bGenerateAbstractClass;
	const bool bWasBlueprintable = Asset.bScriptBlueprintable;
	const FName OldPlacement = Asset.ScriptPlacement;
	const FString OldDisplayName = Asset.BlueprintDisplayName;
	const FString OldToolTip = Asset.BlueprintDescription;
	// Older assets may have settings supplied by UE or by another editor.
	// Removing an option clears it only if the accepted source owned it.
	FClingScriptDocument Accepted;
	const bool bCheckClassOptions = (bWasAbstract && !Doc.bAbstract) ||
		(!OldDisplayName.IsEmpty() && Doc.DisplayName.IsEmpty()) || (!OldToolTip.IsEmpty() && Doc.ToolTip.IsEmpty());
	const bool bTextChanged = !Doc.Text.Equals(Asset.MethodDocument, ESearchCase::CaseSensitive);
	const bool bCheckPropertyMetadata = bTextChanged && Asset.NewVariables.ContainsByPredicate([&](const FBPVariableDescription& Var)
	{
		return Doc.Find(Var.VarName.ToString())->Property.MayRemoveMetadata(Var, Asset.MethodDocument);
	});
	// The class default is editable independently of the C++ initializer.
	// Compare against the last published text *before* adding new K2 fields:
	// the parser will reject the old document once those fields exist.
	// Usually only a function body below all variables changed. The common
	// prefix proves which declarations match without resolving old imports.
	int32 DefaultsEnd = 0;
	if (bTextChanged)
		for (const FBPVariableDescription& Variable : Asset.NewVariables)
			if (Variable.PropertyFlags & CPF_Edit)
				DefaultsEnd = FMath::Max(DefaultsEnd, Doc.Find(Variable.VarName.ToString())->DeclarationEnd);
	const bool bCheckInitializers = DefaultsEnd > 0 && !FStringView(Doc.Text).Left(DefaultsEnd).Equals(
		FStringView(Asset.MethodDocument).Left(DefaultsEnd), ESearchCase::CaseSensitive);
	if ((bCheckClassOptions || bCheckPropertyMetadata || bCheckInitializers) && !Asset.MethodDocument.IsEmpty())
	{
		FString Ignored;
		Parse(Asset, Asset.MethodDocument, Accepted, Ignored);
	}
	TSet<FName> KeepClassDefaults;
	for (const FBPVariableDescription& Variable : Asset.NewVariables)
	{
		if (!(Variable.PropertyFlags & CPF_Edit)) continue;
		const FString Name = Variable.VarName.ToString();
		const FMember* Before = Accepted.Find(Name);
		const FMember* After = Doc.Find(Name);
		// Removing the source initializer hands an editable field back to
		// Class Defaults. Only an explicit value (including {} or 0) writes it.
		if (!bCheckInitializers || (Before && After && Before->Type == After->Type &&
			(!After->bHasInitializer || (Before->bHasInitializer &&
				Accepted.Content(*Before).Equals(Doc.Content(*After), ESearchCase::CaseSensitive)))))
			KeepClassDefaults.Add(Variable.VarName);
	}
	if (bCheckClassOptions)
	{
		if (!Accepted.bAbstract && bWasAbstract) Doc.bAbstract = true;
		if (Accepted.DisplayName.IsEmpty() && Doc.DisplayName.IsEmpty()) Doc.DisplayName = OldDisplayName;
		if (Accepted.ToolTip.IsEmpty() && Doc.ToolTip.IsEmpty()) Doc.ToolTip = OldToolTip;
	}
	const bool bChangesClass = bWasAbstract != Doc.bAbstract || bWasBlueprintable != Doc.bBlueprintable ||
		OldPlacement != Doc.Placement || !OldDisplayName.Equals(Doc.DisplayName, ESearchCase::CaseSensitive) ||
		!OldToolTip.Equals(Doc.ToolTip, ESearchCase::CaseSensitive);
	// Stage edits by existing slot, not declaration order. Changing just a
	// specifier must update both K2 classes without replacing the field GUID.
	TMap<int32, FBPVariableDescription> PropertyEdits;
	for (int32 Index = 0; Index < ExistingCount; ++Index)
	{
		const auto& Name = Program.Fields[Index].Key;
		const FMember* PreviousField = Accepted.Find(Name);
		FBPVariableDescription Variable = Asset.NewVariables[Index];
		if (Doc.Find(Name)->Property.ApplyTo(Variable, PreviousField ? &PreviousField->Property : nullptr))
			PropertyEdits.Add(Index, MoveTemp(Variable));
	}
	const bool bStructural = bLayoutChange || bChangesClass || bChangesGraphs || !PropertyEdits.IsEmpty() ||
		ExistingCount != Program.Fields.Num();
	FClingScriptInstanceState Preserve(bStructural ? ExistingClass : nullptr);
	FScopedTransaction Edit(ClingScriptDocument::EditContext(bStructural),
		INVTEXT("Compile Script Blueprint"), &Asset, Asset.bHasMethodDraft);
	TArray<FName> Added;
	ClingScriptMethodEditor::FGraphEdits GraphEdits;
	TMap<FName, FClingScriptDefault> Previous;
	ClingScriptDocument::FInheritedDefaults Inherited;
	bool bPublished = false;
	ON_SCOPE_EXIT
	{
		if (!bPublished)
		{
			Asset.PendingLayout.Reset();
			if (bChangesClass)
			{
				Asset.bGenerateAbstractClass = bWasAbstract;
				Asset.bScriptBlueprintable = bWasBlueprintable;
				Asset.ScriptPlacement = OldPlacement;
				Asset.BlueprintDisplayName = OldDisplayName;
				Asset.BlueprintDescription = OldToolTip;
			}
			for (auto& Pair : PropertyEdits) Swap(Asset.NewVariables[Pair.Key], Pair.Value);
			GraphEdits.Restore(Asset);
			if (!Added.IsEmpty()) FBlueprintEditorUtils::BulkRemoveMemberVariables(&Asset, Added);
			if (!PropertyEdits.IsEmpty()) FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&Asset);
			if (bLayoutChange || bChangesClass || !PropertyEdits.IsEmpty() || GraphEdits.Changed() || !Added.IsEmpty())
				FKismetEditorUtilities::CompileBlueprint(&Asset);
			for (const auto& Pair : Previous)
				Pair.Value.Write(Asset, Pair.Key, Doc.Find(Pair.Key.ToString())->Type);
			Edit.Cancel();
		}
	};

	// PrepareMethods has succeeded. Apply class options in the same transaction
	// as the graphs, including a class-only edit with no signature changes.
	if (bChangesClass || !PropertyEdits.IsEmpty()) Asset.Modify();
	for (auto& Pair : PropertyEdits) Swap(Asset.NewVariables[Pair.Key], Pair.Value);
	if (bChangesClass)
	{
		Asset.bGenerateAbstractClass = Doc.bAbstract;
		Asset.bScriptBlueprintable = Doc.bBlueprintable;
		Asset.ScriptPlacement = Doc.Placement;
		Asset.BlueprintDisplayName = Doc.DisplayName;
		Asset.BlueprintDescription = Doc.ToolTip;
	}
	for (int32 Index = ExistingCount; Index < Program.Fields.Num(); ++Index)
	{
		const auto& Field = Program.Fields[Index];
		const auto& Decl = *Doc.Find(Field.Key);
		if (!ClingScriptMethodEditor::AddField(Asset, Field.Key, Decl.FieldPin, Error, &Decl.Property)) return false;
		Added.Add(FName(*Field.Key));
		const auto* Dispatcher = Doc.FindDelegate(Field.Value);
		if (Dispatcher && !Dispatcher->AddGraph(Asset, Added.Last(), GraphEdits.Added, Error)) return false;
	}
	if (bChangesClass || !PropertyEdits.IsEmpty() || !Added.IsEmpty())
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&Asset);
	Trace.Step(TEXT("K2 graphs"));
	if (!ClingScriptMethodEditor::EnsureGraphs(Asset, Functions, GraphEdits, Error)) return false;
	if (bLayoutChange)
	{
		auto* Generated = Cast<UClingScriptBlueprintGeneratedClass>(Asset.GeneratedClass);
		if (!Generated || !Generated->UsesLayout(*Candidate.Layout))
		{
			// Plain fields change the native size even when K2 sees no edit.
			FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&Asset);
			FKismetEditorUtilities::CompileBlueprint(&Asset, EBlueprintCompileOptions::SkipSave);
		}
	}
	if (!ValidateDispatchers(Asset, Doc, Candidate, Error)) return false;
	TArray<FProperty*> ResetDefaults;
	for (const FMember& Member : Doc.Members)
	{
		if (Member.bMethod || Member.bCppField) continue;
		const FName Name(*Member.Name);
		if (Doc.FindDelegate(Member.Type) || KeepClassDefaults.Contains(Name)) continue;
		if (!FClingScriptDefault::HasLiteral(Member.Type))
		{
			// The reader only accepts {} or a checked nullptr here. Defer
			// clearing a non-literal value until publication cannot fail.
			if (Member.bHasInitializer)
			{
				FProperty* Field = FindFProperty<FProperty>(Asset.GeneratedClass, Name);
				if (!Field || Field->GetOwnerClass() != Asset.GeneratedClass)
				{
					Error = TEXT("Cannot apply the default for ") + Member.Name;
					return false;
				}
				if (!Field->Identical_InContainer(Asset.GeneratedClass->GetDefaultObject(), nullptr))
				{
					ClingScriptDocument::CollectInheritedDefaults(Asset.GeneratedClass, Field, Inherited);
					ResetDefaults.Add(Field);
				}
			}
			continue;
		}
		FClingScriptDefault Initial, Old;
		if ((Member.Begin != Member.End && !Initial.Parse(Member.Type, Doc.Content(Member))) || !Old.Read(Asset, Name, Member.Type))
		{
			Error = TEXT("Cannot apply the default for ") + Member.Name;
			return false;
		}
		if (Initial.Literal(Member.Type).Equals(Old.Literal(Member.Type), ESearchCase::CaseSensitive)) continue;
		if (FProperty* Field = FindFProperty<FProperty>(Asset.GeneratedClass, Name))
			ClingScriptDocument::CollectInheritedDefaults(Asset.GeneratedClass, Field, Inherited);
		if (Previous.IsEmpty()) Asset.GeneratedClass->GetDefaultObject()->Modify();
		if (!Added.Contains(Name)) Previous.Add(Name, Old);
		if (!Initial.Write(Asset, Name, Member.Type))
		{
			Error = TEXT("Default no longer matches the Blueprint property ") + Member.Name;
			return false;
		}
	}
	const bool bSameDocument = Asset.MethodRevision.IsValid() && !bTextChanged;
	const FGuid Revision = bSameDocument ? Asset.MethodRevision : FGuid::NewGuid();
	Candidate.Revision = Revision;
	Trace.Step(TEXT("Publish and refresh"));
	if (!Asset.PublishMethods(MoveTemp(Candidate), Error)) return false;
	GraphEdits.CommitRemovals(Asset);
	bPublished = true;
	if (!ResetDefaults.IsEmpty())
	{
		UObject* Defaults = Asset.GeneratedClass->GetDefaultObject();
		Defaults->Modify();
		for (FProperty* Field : ResetDefaults) Field->ClearValue_InContainer(Defaults);
	}
	ClingScriptDocument::ApplyInheritedDefaults(Asset.GeneratedClass, Inherited);
	const FString Published = FClingScriptCatalog::Describe(ClingScriptDocument::Interface(Doc, Asset));
	if (Asset.bHasMethodDraft || !bSameDocument || !Asset.PublishedScriptAPI.Equals(Published, ESearchCase::CaseSensitive))
	{
		Asset.Modify();
		Asset.MethodRevision = Revision;
		const auto* Legacy = Doc.Find(TEXT("Evaluate"));
		Asset.SourceCode = Legacy && Legacy->bMethod && Legacy->IsLegacy() ? Doc.Content(*Legacy) : FString();
		Asset.MethodDocument = MoveTemp(Doc.Text);
		Asset.PublishedScriptAPI = Published;
		Asset.bHasMethodDraft = false;
		Asset.MethodDraft.Reset();
		PruneScriptAssets(Asset);
		Asset.MarkPackageDirty();
	}
	ClingScriptDocument::ExportInterface(Doc, Asset);
	ClingScriptDocument::Remember(Asset);
	if (bLayoutChange) ClingScriptDocument::RefreshChildren(Asset);
	FClingScriptCatalog::Invalidate();
	Trace.Finish();
	bSucceeded = true;
	return true;
}
