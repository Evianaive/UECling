#include "Asset/ClingComponentPicker.h"

#include "ClingScriptBlueprint.h"
#include "Components/ActorComponent.h"
#include "DetailLayoutBuilder.h"
#include "DetailWidgetRow.h"
#include "Engine/EngineTypes.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "GameFramework/Actor.h"
#include "IDetailCustomization.h"
#include "IDetailsView.h"
#include "PropertyHandle.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "ClingComponentPicker"

namespace
{
class FClingComponentDefaults final : public IDetailCustomization
{
public:
	void CustomizeDetails(IDetailLayoutBuilder& Builder) override
	{
		TArray<TWeakObjectPtr<UObject>> Targets;
		Builder.GetObjectsBeingCustomized(Targets);
		UObject* CDO = Targets.Num() == 1 ? Targets[0].Get() : nullptr;
		auto* BP = CDO ? Cast<UClingScriptBlueprint>(CDO->GetClass()->ClassGeneratedBy) : nullptr;
		if (!BP || BP->GeneratedClass != CDO->GetClass() || !CDO->HasAnyFlags(RF_ClassDefaultObject) ||
			!BP->ParentClass || BP->NativeScriptHeader.IsEmpty()) return;
		for (TFieldIterator<FStructProperty> It(BP->ParentClass, EFieldIterationFlags::None); It; ++It)
		{
			if (It->Struct != FComponentReference::StaticStruct() || It->ArrayDim != 1 ||
				!It->HasAnyPropertyFlags(CPF_Edit) || It->HasAnyPropertyFlags(CPF_DisableEditOnTemplate | CPF_EditConst) ||
				It->HasAnyPropertyFlags(CPF_NoClear) || It->HasMetaData(TEXT("UseComponentPicker")) || It->HasMetaData(TEXT("AllowedClasses")) ||
				It->HasMetaData(TEXT("DisallowedClasses"))) continue;
			const auto* Reference = It->ContainerPtrToValuePtr<FComponentReference>(CDO);
			if (!Reference->PathToComponent.IsEmpty() || Reference->OtherActor.IsValid() ||
				Reference->OverrideComponent.IsValid()) continue;
			const auto Handle = Builder.GetProperty(It->GetFName(), BP->ParentClass);
			if (!Handle->IsValidHandle()) continue;
			auto Child = Handle->GetChildHandle(GET_MEMBER_NAME_CHECKED(FBaseComponentReference, ComponentProperty));
			if (!Child || !Child->IsValidHandle()) continue;
			if (IDetailPropertyRow* Row = Builder.EditDefaultProperty(Handle))
			{
				// Replace this entire row. In UE 5.9, asking for native children
				// here skips the native CustomizeHeader, which initializes state
				// used by the component reference's child change delegates.
				Row->CustomWidget(false)
				.NameContent()[Handle->CreatePropertyNameWidget()]
				.ValueContent().MinDesiredWidth(100.f)[SNew(SClingComponentPicker, Child.ToSharedRef())];
			}
		}
	}
};
}

TSharedRef<IDetailCustomization> SClingComponentPicker::MakeCustomization()
{
	return MakeShared<FClingComponentDefaults>();
}

void SClingComponentPicker::Install(const TSharedRef<IDetailsView>& View, UClass* ScriptParent)
{
	if (!ScriptParent) return;
	View->RegisterInstancedCustomPropertyLayout(ScriptParent, FOnGetDetailCustomizationInstance::CreateStatic(&MakeCustomization));
}

void SClingComponentPicker::Construct(const FArguments&, TSharedRef<IPropertyHandle> InName)
{
	Name = InName;
	ChildSlot
	[
		SNew(SComboButton)
		.IsEnabled_Lambda([this] { return Owner() && Name->IsEditable(); })
		.ToolTipText(LOCTEXT("Hint", "Bind the variable on this configuration only. After renaming a component, check this selection."))
		.OnGetMenuContent(this, &SClingComponentPicker::MakeMenu)
		.ButtonContent()[SNew(STextBlock).Text(this, &SClingComponentPicker::Current)]
	];
}

UClingScriptBlueprint* SClingComponentPicker::Owner() const
{
	if (!Name->IsValidHandle()) return nullptr;
	TArray<UObject*> Objects;
	Name->GetOuterObjects(Objects);
	UObject* CDO = Objects.Num() == 1 ? Objects[0] : nullptr;
	auto* BP = IsValid(CDO) ? Cast<UClingScriptBlueprint>(CDO->GetClass()->ClassGeneratedBy) : nullptr;
	return IsValid(BP) && BP->GeneratedClass && BP->GeneratedClass->GetDefaultObject(false) == CDO &&
		!BP->GeneratedClass->HasAnyClassFlags(CLASS_NewerVersionExists) ? BP : nullptr;
}

TMap<FName, FString> SClingComponentPicker::Choices() const
{
	TMap<FName, FString> Result;
	auto* BP = Owner();
	if (!BP) return Result;
	UClass* Class = BP->GeneratedClass;
	// Only include variables that FBaseComponentReference::ExtractComponent
	// can actually read on a spawned instance. Never persist a template.
	auto Add = [&](FName Key)
	{
		const auto* Field = FindFProperty<FObjectProperty>(Class, Key);
		if (Field && Field->ArrayDim == 1 && Field->PropertyClass->IsChildOf<UActorComponent>())
			Result.Add(Key, Field->PropertyClass->GetName());
	};
	if (BP->SimpleConstructionScript)
	{
		for (const auto* Node : BP->SimpleConstructionScript->GetAllNodes())
			if (IsValid(Node)) Add(Node->GetVariableName());
	}
	// Native default subobjects may also have a named, reflected member.
	auto* CDO = Class->GetDefaultObject();
	for (TFieldIterator<FObjectProperty> It(BP->ParentClass); It; ++It)
	{
		if (It->ArrayDim == 1 && It->PropertyClass->IsChildOf<UActorComponent>())
		{
			const auto* Component = Cast<UActorComponent>(It->GetObjectPropertyValue_InContainer(CDO));
			if (Component && Component->GetOuter() == CDO && Component->HasAnyFlags(RF_DefaultSubObject)) Add(It->GetFName());
		}
	}
	Result.KeySort(FNameLexicalLess());
	return Result;
}

FText SClingComponentPicker::Current() const
{
	FName Key;
	auto* BP = Owner();
	if (!BP || Name->GetValue(Key) != FPropertyAccess::Success) return FText::GetEmpty();
	if (Key.IsNone()) return LOCTEXT("NoName", "None (root)");
	const auto* Field = FindFProperty<FObjectProperty>(BP->GeneratedClass, Key);
	if (!Field || !Field->PropertyClass->IsChildOf<UActorComponent>())
		return FText::Format(LOCTEXT("Missing", "Missing · {0}"), FText::FromName(Key));
	return FText::FromName(Key);
}

void SClingComponentPicker::Select(FName Component)
{
	// Recheck the current class when a menu outlives a compile. Let UE
	// perform the undo transaction and the normal Blueprint notifications.
	if (Owner() && Name->IsEditable() && (Component.IsNone() || Choices().Contains(Component)))
		Name->SetValue(Component);
}

TSharedRef<SWidget> SClingComponentPicker::MakeMenu()
{
	FMenuBuilder Menu(true, nullptr);
	Menu.AddMenuEntry(LOCTEXT("Clear", "Clear component name"), LOCTEXT("ClearHint", "UE uses the root if no other path is set."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateSP(this, &SClingComponentPicker::Select, FName())));
	for (const auto& Pair : Choices())
	{
		Menu.AddMenuEntry(FText::FromName(Pair.Key), FText::FromString(Pair.Value), FSlateIcon(),
			FUIAction(FExecuteAction::CreateSP(this, &SClingComponentPicker::Select, Pair.Key)));
	}
	return Menu.MakeWidget();
}

#undef LOCTEXT_NAMESPACE
