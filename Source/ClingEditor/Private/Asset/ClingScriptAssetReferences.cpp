// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#include "Asset/SClingScriptViews.h"
#include "Asset/SClingMethodForm.h"
#include "Asset/ClingCompletionPopup.h"
#include "Asset/ClingScriptIncludes.h"
#include "AssetRegistry/AssetData.h"
#include "Blueprint/BlueprintSupport.h"
#include "DragAndDrop/AssetDragDropOp.h"
#include "Framework/Application/SlateApplication.h"
#include "PropertyCustomizationHelpers.h"
#include "ScopedTransaction.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Layout/SScrollBox.h"

#define LOCTEXT_NAMESPACE "ClingScriptAssets"

namespace ClingScriptAssets
{
using FReference = FClingScriptAssetReference;

static FString TypeName(const UClass* Type)
{
	return FString(Type->GetPrefixCPP()) + Type->GetName();
}

static bool Describe(const FAssetData& Data, FReference& Ref)
{
	if (!Data.IsValid() || Data.IsRedirector() || !Data.GetSoftObjectPath().IsAsset()) return false;
	Ref.Target = Data.GetSoftObjectPath();
	UClass* Type = Data.GetClass(EResolveClass::No);
	const FTopLevelAssetPath Generated = Data.GetTagValueRef<FAssetRegistryExportPath>(
		FBlueprintTags::GeneratedClassPath).ToTopLevelAssetPath();
	// Keep a real generated-class reference, including in the registry.
	// Only apply the standard reverse mapping to a verified BP/BP_C pair.
	if (Generated.GetPackageName() == Data.PackageName &&
		Generated.GetAssetName().ToString() == Data.AssetName.ToString() + TEXT("_C"))
	{
		Ref.bGeneratedClass = true;
		Ref.Target = FSoftObjectPath(Generated);
		const auto Parent = Data.GetTagValueRef<FAssetRegistryExportPath>(
			FBlueprintTags::NativeParentClassPath).ToTopLevelAssetPath();
		Type = Parent.IsNull() ? nullptr : FindObjectSafe<UClass>(nullptr, *Parent.ToString());
	}
	// Neither hovering nor accepting a drop needs an asset load. Unloaded
	// script types can still use a known native base or UObject.
	while (Type && (!Type->HasAnyClassFlags(CLASS_Native) ||
		ClingTypedScriptAssets::FindPublicTypeHeader(TypeName(Type)).IsEmpty()))
		Type = Type->GetSuperClass();
	Ref.Type = Type ? Type : UObject::StaticClass();
	return true;
}

static FString PickerPath(const FReference& Ref)
{
	const FString Path = Ref.Target.ToString();
	return Ref.bGeneratedClass && Path.EndsWith(TEXT("_C")) ? Path.LeftChop(2) : Path;
}

static FString Expression(FName Key, const FReference& Ref, bool bLoad)
{
	return FString::Printf(TEXT("%s<%s>(TEXT(\"%s\"))%s"),
		Ref.bGeneratedClass ? TEXT("ScriptClass") : TEXT("ScriptAsset"),
		*TypeName(Ref.Type.Get()), *Key.ToString(), bLoad ? TEXT(".LoadSynchronous()") : TEXT(""));
}
}

bool SClingScriptViews::CanInsertAsset() const
{
	if (!CanEdit() || !Asset->NativeScriptHeader.IsEmpty() || Level != ELevel::Source) return false;
	if (MethodForm && !MethodForm->IsEditingBody()) return false;
	if (View == EView::Members && !MethodForm)
	{
		if (Adding) return false;
		const auto* Member = Doc.Find(Selected);
		if (!Member || !Member->bMethod) return false;
	}
	const auto Editor = ActiveEditor();
	const auto Input = Editor ? Editor->GetTextWidget() : nullptr;
	return Input && !Input->IsTextReadOnly();
}

TOptional<FTextLocation> SClingScriptViews::AssetDropLocation(const FDragDropEvent& Event) const
{
	const auto Drag = Event.GetOperationAs<FAssetDragDropOp>();
	if (!Drag || !CanInsertAsset() || Drag->HasAssetPaths() || Drag->GetAssets().Num() != 1) return {};
	const auto Input = ActiveEditor()->GetTextWidget();
	const auto& Geometry = Input->GetCachedGeometry();
	if (!Geometry.IsUnderLocation(Event.GetScreenSpacePosition())) return {};
	const auto Info = Input->GetMetaData<FCppCompletionLayoutV1>();
	const auto Layout = Info ? Info->Layout.Pin() : nullptr;
	if (!Layout) return {};
	return Layout->GetTextLocationAt(Geometry.AbsoluteToLocal(Event.GetScreenSpacePosition()) * Layout->GetScale());
}

FReply SClingScriptViews::OnDragOver(const FGeometry& Geometry, const FDragDropEvent& Event)
{
	const auto Drag = Event.GetOperationAs<FAssetDragDropOp>();
	if (!Drag) return FReply::Unhandled();
	if (!AssetDropLocation(Event).IsSet())
	{
		Drag->ResetToDefaultToolTip();
		return FReply::Unhandled();
	}
	Drag->SetToolTip(FText::Format(Event.IsShiftDown()
		? LOCTEXT("Load", "Insert {0} with LoadSynchronous()")
		: LOCTEXT("Drop", "Insert {0} as a soft reference   ·   Shift to load explicitly"),
		FText::FromName(Drag->GetAssets()[0].AssetName)), FAppStyle::GetBrush("Graph.ConnectorFeedback.OK"));
	return FReply::Handled();
}

void SClingScriptViews::OnDragLeave(const FDragDropEvent& Event)
{
	if (const auto Drag = Event.GetOperationAs<FAssetDragDropOp>()) Drag->ResetToDefaultToolTip();
	SCompoundWidget::OnDragLeave(Event);
}

FReply SClingScriptViews::OnDrop(const FGeometry& Geometry, const FDragDropEvent& Event)
{
	const auto Location = AssetDropLocation(Event);
	if (!Location.IsSet()) return FReply::Unhandled();
	const auto Input = ActiveEditor()->GetTextWidget();
	Input->ClearSelection();
	Input->GoTo(Location.GetValue());
	if (!InsertAsset(Event.GetOperationAs<FAssetDragDropOp>()->GetAssets()[0], Event.IsShiftDown()))
		SetStatus(LOCTEXT("BadAsset", "Choose one saved asset, not a folder or redirector."), true);
	return FReply::Handled().SetUserFocus(Input.ToSharedRef(), EFocusCause::SetDirectly);
}

bool SClingScriptViews::InsertAssetExpression(FName Key, const FClingScriptAssetReference& Ref, bool bLoad)
{
	if (!CanInsertAsset() || !Ref.Type) return false;
	auto Input = ActiveEditor()->GetTextWidget();
	const FString Header = ClingTypedScriptAssets::FindPublicTypeHeader(ClingScriptAssets::TypeName(Ref.Type));
	if (!Header.IsEmpty()) ChosenHeaders.AddUnique(Header);
	ChosenHeaders.AddUnique(TEXT("UObject/SoftObjectPtr.h"));
	DismissSuggestions();
	Input->InsertTextAtCursor(ClingScriptAssets::Expression(Key, Ref, bLoad));
	ChosenHeaders.Reset();
	FSlateApplication::Get().SetKeyboardFocus(Input, EFocusCause::SetDirectly);
	return true;
}

bool SClingScriptViews::InsertAsset(const FAssetData& Data, bool bLoad)
{
	FClingScriptAssetReference Ref;
	if (!CanInsertAsset() || !ClingScriptAssets::Describe(Data, Ref)) return false;
	FScopedTransaction Transaction(LOCTEXT("Insert", "Insert Script Blueprint asset reference"), !MethodForm);
	for (const auto* Bindings : {&Asset->ScriptAssets, &FormAssets})
	{
		for (const auto& Existing : *Bindings)
			if (Existing.Value.Target == Ref.Target)
				return InsertAssetExpression(Existing.Key, Existing.Value, bLoad);
	}
	FString Stem = Data.AssetName.ToString();
	for (TCHAR& C : Stem) if (!FChar::IsAlnum(C) && C != '_') C = '_';
	if (Stem.IsEmpty() || Stem.Equals(TEXT("None"), ESearchCase::IgnoreCase)) Stem = TEXT("Asset");
	FName Key(*Stem);
	for (int32 I = 2; Asset->ScriptAssets.Contains(Key) || FormAssets.Contains(Key); ++I)
		Key = FName(*FString::Printf(TEXT("%s_%d"), *Stem, I));
	// A signature form owns a private body until Apply. Cancel must not leave
	// its dependencies behind or change the currently running script.
	if (!MethodForm) Asset->Modify();
	auto& Bindings = MethodForm ? FormAssets : Asset->ScriptAssets;
	Bindings.Add(Key, Ref);
	if (InsertAssetExpression(Key, Ref, bLoad)) return true;
	Bindings.Remove(Key);
	return false;
}

void SClingScriptViews::SetAssetTarget(const FAssetData& Data, FName Key)
{
	if (!CanEdit() || Level != ELevel::Source || !Asset->NativeScriptHeader.IsEmpty()) return;
	if (Key.IsNone())
	{
		if (InsertAsset(Data, false)) FSlateApplication::Get().DismissAllMenus();
		return;
	}
	auto* Ref = Asset->ScriptAssets.Find(Key);
	if (!Ref || MethodForm) return;
	FClingScriptAssetReference Next;
	if (Data.IsValid() && (!ClingScriptAssets::Describe(Data, Next) ||
		Ref->bGeneratedClass != Next.bGeneratedClass || !Ref->Type || !Next.Type->IsChildOf(Ref->Type)))
	{
		SetStatus(LOCTEXT("Incompatible", "Choose a compatible asset. The current reference has been kept."), true);
		return;
	}
	if (Ref->Target == Next.Target) return;
	FScopedTransaction Edit(LOCTEXT("Reassign", "Change Script Blueprint asset reference"));
	Asset->Modify();
	Ref->Target = Next.Target;
	SetStatus(LOCTEXT("Reassigned", "Asset reference changed. Save to update the Reference Viewer. No C++ compile needed."));
}

bool SClingScriptViews::CanChangeAsset() const
{
	return CanEdit() && !HasSignatureForm() && Level == ELevel::Source && Asset->NativeScriptHeader.IsEmpty();
}

FString SClingScriptViews::AssetPickerPath(FName Key) const
{
	const auto* Value = Asset.IsValid() ? Asset->ScriptAssets.Find(Key) : nullptr;
	return Value ? ClingScriptAssets::PickerPath(*Value) : FString();
}

FReply SClingScriptViews::ReuseAsset(FName Key)
{
	const auto* Value = Asset.IsValid() ? Asset->ScriptAssets.Find(Key) : nullptr;
	if (Value && InsertAssetExpression(Key, *Value, false)) FSlateApplication::Get().DismissAllMenus();
	return FReply::Handled();
}

FReply SClingScriptViews::FindAssetUse(FName Key)
{
	if (!CanChangeAsset()) return FReply::Handled();
	FSlateApplication::Get().DismissAllMenus();
	const bool bFromMember = View != EView::Text;
	if (bFromMember) ShowText();
	else SyncEditorIncludes();
	if (!Code || !Code->GetTextWidget()) return FReply::Handled();
	const auto Input = Code->GetTextWidget();
	const auto At = Code->GetCursorLocation();
	const FString Quoted = TEXT("\"") + Key.ToString() + TEXT("\"");
	const SMultiLineEditableText& Text = *Input;
	FString Row;
	FTextLocation First(INDEX_NONE, 0);
	for (int32 Line = 0; Line < Text.GetTextLineCount(); ++Line)
	{
		Text.GetTextLine(Line, Row);
		for (int32 Start = 0; Start < Row.Len(); )
		{
			const int32 Offset = Row.Find(Quoted, ESearchCase::IgnoreCase, ESearchDir::FromStart, Start);
			if (Offset == INDEX_NONE) break;
			if (First.GetLineIndex() == INDEX_NONE) First = FTextLocation(Line, Offset);
			if (bFromMember || Line > At.GetLineIndex() || (Line == At.GetLineIndex() && Offset > At.GetOffset()))
			{
				JumpTo(Line, Offset);
				return FReply::Handled().SetUserFocus(Input.ToSharedRef(), EFocusCause::SetDirectly);
			}
			Start = Offset + Quoted.Len();
		}
	}
	if (First.GetLineIndex() != INDEX_NONE) JumpTo(First.GetLineIndex(), First.GetOffset());
	else SetStatus(LOCTEXT("Unreferenced", "This key has no quoted use in the current draft."));
	return FReply::Handled().SetUserFocus(Input.ToSharedRef(), EFocusCause::SetDirectly);
}

TSharedRef<SWidget> SClingScriptViews::MakeAssetMenu()
{
	auto Rows = SNew(SVerticalBox);
	Rows->AddSlot().AutoHeight().Padding(6)[
		SNew(STextBlock).Text(LOCTEXT("Intro", "Insert a soft reference at the cursor"))];
	Rows->AddSlot().AutoHeight().Padding(6, 2, 6, 8)[
		SNew(SObjectPropertyEntryBox)
		.IsEnabled(this, &SClingScriptViews::CanInsertAsset)
		.AllowClear(false).DisplayThumbnail(false).AllowCreate(false)
		.OnObjectChanged(this, &SClingScriptViews::SetAssetTarget, FName())];
	if (Asset.IsValid())
	{
		TArray<FName> Keys;
		Asset->ScriptAssets.GetKeys(Keys);
		Keys.Sort(FNameLexicalLess());
		for (FName Key : Keys)
		{
			const auto& Ref = Asset->ScriptAssets.FindChecked(Key);
			if (!Ref.Type) continue;
			Rows->AddSlot().AutoHeight().Padding(6, 6, 6, 1)[
				SNew(STextBlock).Text(FText::FromString(Key.ToString() + TEXT("   ·   ") +
					(Ref.bGeneratedClass ? TEXT("Class   ") : TEXT("")) + ClingScriptAssets::TypeName(Ref.Type)))];
			Rows->AddSlot().AutoHeight().Padding(6, 1, 6, 5)[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)[
					SNew(SObjectPropertyEntryBox)
					.IsEnabled(this, &SClingScriptViews::CanChangeAsset)
					.AllowedClass(Ref.bGeneratedClass ? UBlueprint::StaticClass() : Ref.Type.Get())
					.AllowCreate(false).DisplayThumbnail(false)
					.ObjectPath(this, &SClingScriptViews::AssetPickerPath, Key)
					.OnObjectChanged(this, &SClingScriptViews::SetAssetTarget, Key)]
				+ SHorizontalBox::Slot().AutoWidth().Padding(4, 0, 0, 0)[
					SNew(SButton).Text(LOCTEXT("Reuse", "Insert"))
					.IsEnabled(this, &SClingScriptViews::CanInsertAsset)
					.OnClicked(this, &SClingScriptViews::ReuseAsset, Key)]
				+ SHorizontalBox::Slot().AutoWidth().Padding(4, 0, 0, 0)[
					SNew(SButton).Text(LOCTEXT("Find", "Find"))
					.ToolTipText(LOCTEXT("FindHint", "Jump to the next quoted occurrence of this reference key in C++ Source."))
					.IsEnabled(this, &SClingScriptViews::CanChangeAsset)
					.OnClicked(this, &SClingScriptViews::FindAssetUse, Key)]];
		}
	}
	return SNew(SBox).WidthOverride(410.f).MaxDesiredHeight(464.f)[SNew(SScrollBox) + SScrollBox::Slot()[Rows]];
}

#undef LOCTEXT_NAMESPACE
