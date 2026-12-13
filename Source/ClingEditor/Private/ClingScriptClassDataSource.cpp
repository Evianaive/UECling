#include "ClingScriptClassDataSource.h"

#include "AssetRegistry/AssetData.h"
#include "AssetThumbnail.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptClassBrowser.h"
#include "ClingSourceAccess.h"
#include "ContentBrowserDataSubsystem.h"
#include "CoreGlobals.h"
#include "IContentBrowserDataModule.h"
#include "Misc/CoreDelegates.h"
#include "Misc/PackageName.h"
#include "Misc/PathViews.h"
#include "Misc/Paths.h"
#include "UObject/Class.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#define LOCTEXT_NAMESPACE "ClingScriptClassBrowser"

namespace
{
const FName GameClasses(TEXT("/Classes_Game"));
const FName ScriptClasses(TEXT("/Classes_Game/ScriptClasses"));
const FName AllFolder(TEXT("/All"));
const FName RootFolder(TEXT("/"));
const FName ClassAttribute(TEXT("Class"));
const FName TypeAttribute(TEXT("Type"));

TStrongObjectPtr<UClingScriptClassDataSource> DataSource;
FDelegateHandle EngineInitHandle;

FText GameClassesLabel() { return LOCTEXT("GameClasses", "C++ Classes"); }
FText ScriptClassesLabel() { return LOCTEXT("ScriptClasses", "Script Classes"); }

bool IncludesScriptClasses(EContentBrowserItemCategoryFilter Categories, EContentBrowserItemAttributeFilter Attributes)
{
	return EnumHasAnyFlags(Categories, EContentBrowserItemCategoryFilter::IncludeClasses)
		&& EnumHasAnyFlags(Attributes, EContentBrowserItemAttributeFilter::IncludeProject);
}

bool ContainsChild(FName Parent, FName Child, bool bRecursive)
{
	const FNameBuilder ParentText(Parent);
	const FNameBuilder ChildText(Child);
	const FStringView ImmediateParent = FPathViews::GetPath(ChildText);
	return Parent != Child && (bRecursive ? FPathViews::IsParentPathOf(ParentText, ChildText)
		: ImmediateParent.IsEmpty() ? Parent == RootFolder : ImmediateParent.Equals(ParentText, ESearchCase::IgnoreCase));
}

const FClingScriptClassFilter* GetFilter(const UContentBrowserDataSource* Source, const FContentBrowserDataCompiledFilter& Filter)
{
	const FContentBrowserDataFilterList* Filters = Filter.CompiledFilters.Find(Source);
	return Filters ? Filters->FindFilter<FClingScriptClassFilter>() : nullptr;
}

void RegisterEditorDataSource()
{
	if (DataSource.IsValid())
	{
		return;
	}
	if (UContentBrowserDataSubsystem* Subsystem = IContentBrowserDataModule::Get().GetSubsystem())
	{
		DataSource.Reset(NewObject<UClingScriptClassDataSource>(GetTransientPackage(), TEXT("UEClingScriptClasses")));
		DataSource->Initialize();
		Subsystem->ActivateDataSource(DataSource->GetFName());
	}
}
}

void UClingScriptClassDataSource::Initialize()
{
	Super::Initialize(false);
	ClassChangedHandle = ClingFileScripts::OnActiveClassChanged().AddUObject(this, &UClingScriptClassDataSource::RefreshActiveClass);
	RefreshActiveClass();
	Super::RegisterDataSource();
}

void UClingScriptClassDataSource::Shutdown()
{
	if (ClassChangedHandle.IsValid())
	{
		ClingFileScripts::OnActiveClassChanged().Remove(ClassChangedHandle);
		ClassChangedHandle.Reset();
	}
	Super::Shutdown();
}

void UClingScriptClassDataSource::BuildRootPathVirtualTree()
{
	Super::BuildRootPathVirtualTree();
	RootPathAdded(FNameBuilder(GameClasses));
}

FName UClingScriptClassDataSource::VirtualPath(FName Path)
{
	FName Converted;
	TryConvertInternalPathToVirtual(Path, Converted);
	return Converted;
}

FName UClingScriptClassDataSource::GetClassFolderVirtualPath()
{
	return VirtualPath(ScriptClasses);
}

FContentBrowserItemData UClingScriptClassDataSource::MakeFolder(FName Path, const FText& Label)
{
	return FContentBrowserItemData(this, EContentBrowserItemFlags::Type_Folder | EContentBrowserItemFlags::Category_Class,
		VirtualPath(Path), FPackageName::GetShortFName(Path), Label, nullptr, Path);
}

FContentBrowserItemData UClingScriptClassDataSource::MakeClass(FName ItemPath, const FClassItem& Entry)
{
	return FContentBrowserItemData(this, EContentBrowserItemFlags::Type_File | EContentBrowserItemFlags::Category_Class,
		VirtualPath(ItemPath), Entry.ClassPath.GetAssetName(), FText(), nullptr, ItemPath);
}

void UClingScriptClassDataSource::RefreshActiveClass()
{
	check(IsInGameThread());
	TMap<FName, FClassItem> NewClasses;
	for (const ClingFileScripts::FSourceClass& Source : ClingFileScripts::GetStatus().Classes)
	{
		const FTopLevelAssetPath ClassPath(Source.ClassPath);
		if (!ClassPath.GetAssetName().IsNone())
		{
			const FName ItemPath(*(ScriptClasses.ToString() / ClassPath.GetAssetName().ToString()));
			NewClasses.Add(ItemPath, {ClassPath, Source.SourceFile, Source.SourceLine});
		}
	}
	for (const auto& [Path, Entry] : Classes)
	{
		if (!NewClasses.Contains(Path))
		{
			QueueItemDataUpdate(FContentBrowserItemDataUpdate::MakeItemRemovedUpdate(MakeClass(Path, Entry)));
		}
	}
	if (!Classes.IsEmpty() && NewClasses.IsEmpty())
	{
		QueueItemDataUpdate(FContentBrowserItemDataUpdate::MakeItemRemovedUpdate(MakeFolder(ScriptClasses, ScriptClassesLabel())));
		QueueItemDataUpdate(FContentBrowserItemDataUpdate::MakeItemRemovedUpdate(MakeFolder(GameClasses, GameClassesLabel())));
	}
	else if (Classes.IsEmpty() && !NewClasses.IsEmpty())
	{
		QueueItemDataUpdate(FContentBrowserItemDataUpdate::MakeItemAddedUpdate(MakeFolder(GameClasses, GameClassesLabel())));
		QueueItemDataUpdate(FContentBrowserItemDataUpdate::MakeItemAddedUpdate(MakeFolder(ScriptClasses, ScriptClassesLabel())));
	}
	// A structural reload can replace the UClass at the same path.
	for (const auto& [Path, Entry] : NewClasses)
	{
		QueueItemDataUpdate(Classes.Contains(Path) ? FContentBrowserItemDataUpdate::MakeItemModifiedUpdate(MakeClass(Path, Entry))
			: FContentBrowserItemDataUpdate::MakeItemAddedUpdate(MakeClass(Path, Entry)));
	}
	Classes = MoveTemp(NewClasses);
}

void UClingScriptClassDataSource::CompileFilter(FName InPath, const FContentBrowserDataFilter& InFilter,
	FContentBrowserDataCompiledFilter& OutFilter)
{
	const FContentBrowserDataCollectionFilter* CollectionFilter = InFilter.ExtraFilters.FindFilter<FContentBrowserDataCollectionFilter>();
	if (!IncludesScriptClasses(InFilter.ItemCategoryFilter, InFilter.ItemAttributeFilter)
		|| (CollectionFilter && !CollectionFilter->Collections.IsEmpty()))
	{
		return;
	}
	const FName Root = VirtualPath(GameClasses);
	const FName Folder = GetClassFolderVirtualPath();
	FClingScriptClassFilter& Filter = OutFilter.CompiledFilters.FindOrAdd(this).FindOrAddFilter<FClingScriptClassFilter>();
	if (EnumHasAnyFlags(InFilter.ItemTypeFilter, EContentBrowserItemTypeFilter::IncludeFolders))
	{
		Filter.bRoot = ContainsChild(InPath, Root, InFilter.bRecursivePaths);
		Filter.bFolder = ContainsChild(InPath, Folder, InFilter.bRecursivePaths);
		Filter.bAll = InPath == RootFolder && ContainsChild(AllFolder, Root, false);
	}
	Filter.bClass = EnumHasAnyFlags(InFilter.ItemTypeFilter, EContentBrowserItemTypeFilter::IncludeFiles)
		&& (InPath == Folder || (InFilter.bRecursivePaths && ContainsChild(InPath, Folder, true)));
}

void UClingScriptClassDataSource::EnumerateItemsMatchingFilter(const FContentBrowserDataCompiledFilter& InFilter,
	TFunctionRef<bool(FContentBrowserItemData&&)> InCallback)
{
	const FClingScriptClassFilter* Filter = GetFilter(this, InFilter);
	if (!Filter || Classes.IsEmpty())
	{
		return;
	}
	if (Filter->bAll && !InCallback(CreateVirtualFolderItem(AllFolder)))
	{
		return;
	}
	if (Filter->bRoot && !InCallback(MakeFolder(GameClasses, GameClassesLabel())))
	{
		return;
	}
	if (Filter->bFolder && !InCallback(MakeFolder(ScriptClasses, ScriptClassesLabel())))
	{
		return;
	}
	if (Filter->bClass)
	{
		for (const auto& [Path, Entry] : Classes)
		{
			if (!InCallback(MakeClass(Path, Entry)))
			{
				break;
			}
		}
	}
}

void UClingScriptClassDataSource::EnumerateItemsAtPath(FName InPath, EContentBrowserItemTypeFilter InFilter,
	TFunctionRef<bool(FContentBrowserItemData&&)> InCallback)
{
	if (Classes.IsEmpty())
	{
		return;
	}
	if (EnumHasAnyFlags(InFilter, EContentBrowserItemTypeFilter::IncludeFolders))
	{
		if (InPath == VirtualPath(GameClasses))
		{
			InCallback(MakeFolder(GameClasses, GameClassesLabel()));
			return;
		}
		if (InPath == GetClassFolderVirtualPath())
		{
			InCallback(MakeFolder(ScriptClasses, ScriptClassesLabel()));
			return;
		}
	}
	if (EnumHasAnyFlags(InFilter, EContentBrowserItemTypeFilter::IncludeFiles))
	{
		for (const auto& [Path, Entry] : Classes)
		{
			if (InPath == VirtualPath(Path))
			{
				InCallback(MakeClass(Path, Entry));
				return;
			}
		}
	}
}

bool UClingScriptClassDataSource::IsFolderVisible(FName InPath, EContentBrowserIsFolderVisibleFlags,
	const FContentBrowserFolderContentsFilter& InFilter)
{
	return !Classes.IsEmpty() && IncludesScriptClasses(InFilter.ItemCategoryFilter, InFilter.ItemAttributeFilter)
		&& (InPath == VirtualPath(GameClasses) || InPath == GetClassFolderVirtualPath() || InPath == AllFolder);
}

bool UClingScriptClassDataSource::DoesItemPassFilter(const FContentBrowserItemData& Item, const FContentBrowserDataCompiledFilter& InFilter)
{
	const FClingScriptClassFilter* Filter = GetFilter(this, InFilter);
	if (!Filter || Item.GetOwnerDataSource() != this || Classes.IsEmpty())
	{
		return false;
	}
	const FName InternalPath = Item.GetInternalPath();
	return (Filter->bRoot && InternalPath == GameClasses) || (Filter->bFolder && InternalPath == ScriptClasses)
		|| (Filter->bClass && FindClassItem(Item)) || (Filter->bAll && Item.GetVirtualPath() == AllFolder);
}

const UClingScriptClassDataSource::FClassItem* UClingScriptClassDataSource::FindClassItem(const FContentBrowserItemData& Item) const
{
	return Item.GetOwnerDataSource() == this && Item.IsFile() ? Classes.Find(Item.GetInternalPath()) : nullptr;
}

bool UClingScriptClassDataSource::GetItemSource(const FContentBrowserItemData& Item, FString& OutFile, int32& OutLine) const
{
	const FClassItem* Entry = FindClassItem(Item);
	if (!Entry || Entry->SourceFile.IsEmpty() || Entry->SourceLine < 1)
	{
		return false;
	}
	OutFile = Entry->SourceFile;
	OutLine = Entry->SourceLine;
	return true;
}

bool UClingScriptClassDataSource::GetItemPhysicalPath(const FContentBrowserItemData& Item, FString& OutDiskPath)
{
	int32 Line = 0;
	return GetItemSource(Item, OutDiskPath, Line);
}

bool UClingScriptClassDataSource::CanEditItem(const FContentBrowserItemData& Item, FText* OutError)
{
	FString File;
	int32 Line = 0;
	if (GetItemSource(Item, File, Line) && FPaths::FileExists(File))
	{
		return true;
	}
	if (OutError)
	{
		*OutError = LOCTEXT("SourceUnavailable", "The script declaration file is unavailable.");
	}
	return false;
}

bool UClingScriptClassDataSource::EditItem(const FContentBrowserItemData& Item)
{
	FString File;
	int32 Line = 0;
	return GetItemSource(Item, File, Line) && FClingSourceAccessModule::EnsureFileOpenInIDE(File, Line);
}

bool UClingScriptClassDataSource::GetItemAttribute(const FContentBrowserItemData& Item, bool, FName Key,
	FContentBrowserItemDataAttributeValue& OutValue)
{
	if (!FindClassItem(Item))
	{
		return false;
	}
	if (Key == ContentBrowserItemAttributes::ItemTypeName || Key == ClassAttribute || Key == TypeAttribute)
	{
		OutValue.SetValue(ClassAttribute);
		return true;
	}
	if (Key == ContentBrowserItemAttributes::ItemTypeDisplayName)
	{
		OutValue.SetValue(LOCTEXT("ScriptClassType", "C++ Script Class"));
		return true;
	}
	return false;
}

bool UClingScriptClassDataSource::AppendItemReference(const FContentBrowserItemData& Item, FString& OutReference)
{
	FAssetData Asset;
	if (!Legacy_TryGetAssetData(Item, Asset))
	{
		return false;
	}
	OutReference += Asset.GetExportTextName();
	return true;
}

bool UClingScriptClassDataSource::AppendItemObjectPath(const FContentBrowserItemData& Item, FString& OutPath)
{
	const FClassItem* Entry = FindClassItem(Item);
	if (!Entry)
	{
		return false;
	}
	OutPath += Entry->ClassPath.ToString();
	return true;
}

bool UClingScriptClassDataSource::UpdateThumbnail(const FContentBrowserItemData& Item, FAssetThumbnail& Thumbnail)
{
	FAssetData Asset;
	if (!Legacy_TryGetAssetData(Item, Asset))
	{
		return false;
	}
	Thumbnail.SetAsset(Asset);
	return true;
}

bool UClingScriptClassDataSource::Legacy_TryGetAssetData(const FContentBrowserItemData& Item, FAssetData& OutAssetData)
{
	if (const FClassItem* Entry = FindClassItem(Item))
	{
		if (const UClass* Class = FindObjectSafe<UClass>(Entry->ClassPath))
		{
			OutAssetData = FAssetData(Class);
			return true;
		}
	}
	return false;
}

namespace ClingScriptClassBrowser
{
void Startup()
{
	if (!IsRunningCommandlet())
	{
		EngineInitHandle = FCoreDelegates::GetOnPostEngineInit().AddStatic(&RegisterEditorDataSource);
		if (GIsRunning)
		{
			RegisterEditorDataSource();
		}
	}
}

void Shutdown()
{
	FCoreDelegates::GetOnPostEngineInit().Remove(EngineInitHandle);
	EngineInitHandle.Reset();
	if (DataSource.IsValid())
	{
		DataSource->Shutdown();
		DataSource.Reset();
	}
}

bool FindClassItem(const FString& ClassPath, FName& OutVirtualPath, FString& OutSourceFile, int32& OutSourceLine)
{
	IContentBrowserDataModule* Module = IContentBrowserDataModule::GetPtr();
	UContentBrowserDataSubsystem* Subsystem = Module ? Module->GetSubsystem() : nullptr;
	if (!DataSource.IsValid() || !Subsystem)
	{
		return false;
	}
	FContentBrowserDataFilter Filter;
	Filter.ItemTypeFilter = EContentBrowserItemTypeFilter::IncludeFiles;
	Filter.ItemCategoryFilter = EContentBrowserItemCategoryFilter::IncludeClasses;
	Filter.ItemAttributeFilter = EContentBrowserItemAttributeFilter::IncludeProject;
	FContentBrowserDataCompiledFilter Compiled;
	Subsystem->CompileFilter(DataSource->GetClassFolderVirtualPath(), Filter, Compiled);
	bool bFound = false;
	Subsystem->EnumerateItemsMatchingFilter(Compiled, [&](FContentBrowserItemData&& Item)
	{
		FString Path;
		if (DataSource->AppendItemObjectPath(Item, Path) && Path == ClassPath
			&& DataSource->GetItemSource(Item, OutSourceFile, OutSourceLine))
		{
			OutVirtualPath = Item.GetVirtualPath();
			bFound = true;
			return false;
		}
		return true;
	});
	return bFound;
}
}

#undef LOCTEXT_NAMESPACE
