#pragma once

#include "ContentBrowserDataSource.h"
#include "UObject/TopLevelAssetPath.h"
#include "ClingScriptClassDataSource.generated.h"

USTRUCT()
struct FClingScriptClassFilter
{
	GENERATED_BODY()

	UPROPERTY() bool bRoot = false;
	UPROPERTY() bool bFolder = false;
	UPROPERTY() bool bClass = false;
	UPROPERTY() bool bAll = false;
};

UCLASS(Transient)
class UClingScriptClassDataSource final : public UContentBrowserDataSource
{
	GENERATED_BODY()

public:
	void Initialize();
	void Shutdown() override;
	void CompileFilter(FName InPath, const FContentBrowserDataFilter& InFilter, FContentBrowserDataCompiledFilter& OutFilter) override;
	void EnumerateItemsMatchingFilter(const FContentBrowserDataCompiledFilter& InFilter,
		TFunctionRef<bool(FContentBrowserItemData&&)> InCallback) override;
	void EnumerateItemsAtPath(FName InPath, EContentBrowserItemTypeFilter InFilter,
		TFunctionRef<bool(FContentBrowserItemData&&)> InCallback) override;
	bool DoesItemPassFilter(const FContentBrowserItemData& Item, const FContentBrowserDataCompiledFilter& InFilter) override;
	bool IsFolderVisible(FName InPath, EContentBrowserIsFolderVisibleFlags InFlags, const FContentBrowserFolderContentsFilter& InFilter) override;
	bool GetItemAttribute(const FContentBrowserItemData& Item, bool bIncludeMetaData, FName Key,
		FContentBrowserItemDataAttributeValue& OutValue) override;
	bool GetItemPhysicalPath(const FContentBrowserItemData& Item, FString& OutDiskPath) override;
	bool CanEditItem(const FContentBrowserItemData& Item, FText* OutError) override;
	bool EditItem(const FContentBrowserItemData& Item) override;
	bool AppendItemReference(const FContentBrowserItemData& Item, FString& OutReference) override;
	bool AppendItemObjectPath(const FContentBrowserItemData& Item, FString& OutPath) override;
	bool UpdateThumbnail(const FContentBrowserItemData& Item, FAssetThumbnail& Thumbnail) override;
	bool Legacy_TryGetAssetData(const FContentBrowserItemData& Item, FAssetData& OutAssetData) override;

	FName GetClassFolderVirtualPath();
	bool GetItemSource(const FContentBrowserItemData& Item, FString& OutFile, int32& OutLine) const;

protected:
	void BuildRootPathVirtualTree() override;

private:
	struct FClassItem
	{
		FTopLevelAssetPath ClassPath;
		FString SourceFile;
		int32 SourceLine = 0;
	};

	void RefreshActiveClass();
	const FClassItem* FindClassItem(const FContentBrowserItemData& Item) const;
	FName VirtualPath(FName Path);
	FContentBrowserItemData MakeFolder(FName Path, const FText& Label);
	FContentBrowserItemData MakeClass(FName ItemPath, const FClassItem& Entry);

	FDelegateHandle ClassChangedHandle;
	TMap<FName, FClassItem> Classes;
};
