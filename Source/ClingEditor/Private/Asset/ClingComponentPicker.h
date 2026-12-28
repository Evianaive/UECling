#pragma once

#include "CoreMinimal.h"
#include "Widgets/SCompoundWidget.h"

class IDetailCustomization;
class IDetailsView;
class IPropertyHandle;
class UClingScriptBlueprint;

// Installed only on the Asset Defaults inspector of a script Actor editor.
class SClingComponentPicker final : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SClingComponentPicker) {}
	SLATE_END_ARGS()

	static TSharedRef<IDetailCustomization> MakeCustomization();
	static void Install(const TSharedRef<IDetailsView>& View, UClass* ScriptParent);
	void Construct(const FArguments&, TSharedRef<IPropertyHandle> InName);

private:
#if WITH_DEV_AUTOMATION_TESTS
	friend class FClingNativePropertyTest;
#endif
	UClingScriptBlueprint* Owner() const;
	TMap<FName, FString> Choices() const;
	TSharedRef<SWidget> MakeMenu();
	FText Current() const;
	void Select(FName Component);
	TSharedPtr<IPropertyHandle> Name;
};
