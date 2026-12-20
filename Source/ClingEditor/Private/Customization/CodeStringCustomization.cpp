#include "CodeStringCustomization.h"

#include "CodeString.h"
#include "DetailLayoutBuilder.h"
#include "DetailWidgetRow.h"
#include "IDetailPropertyRow.h"
#include "K2Node_ExecuteCppScript.h"
#include "MyTestInterpreter.h"
#include "PropertyHandle.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Widgets/Layout/SBox.h"

namespace
{
	// Bind the actual property handle so edits, undo and IDE changes follow
	// the same transaction path as the regular details panel.
	TSharedRef<SWidget> CodeProperty(TSharedRef<IPropertyHandle> Property, TSharedPtr<IPropertyHandle> Includes = nullptr)
	{
		TArray<UObject*> Owners;
		Property->GetOuterObjects(Owners);
		const FString Key = Owners.Num() == 1 ? GetPathNameSafe(Owners[0]) + TEXT("/") + Property->GeneratePathToProperty() : FString();
		const auto CanEdit = [Property, Node = TWeakObjectPtr<UK2Node_ExecuteCppScript>(
			Owners.Num() == 1 ? Cast<UK2Node_ExecuteCppScript>(Owners[0]) : nullptr)]
		{
			return Property->IsValidHandle() && !Property->IsEditConst() && (!Node.IsValid() || !Node->bFileOpenedInIDE);
		};
		return SNew(SBox).MinDesiredHeight(Includes ? 96.f : 40.f)
		[
			SNew(SClingCodeEditor)
				.Compact(true)
				.DocumentKey(Key)
				.BuildContext_Lambda([Includes](FString& Before, FString& After)
				{
					Before = TEXT("#include \"CoreMinimal.h\"\n");
					if (Includes && Includes->IsValidHandle())
					{
						FString Headers;
						Includes->GetValue(Headers);
						Before += Headers + TEXT("\nvoid UEClingSnippet()\n{\n");
						After = TEXT("\n}\n");
					}
				})
				.Text_Lambda([Property]
				{
					FString Code;
					if (Property->IsValidHandle()) Property->GetValue(Code);
					return FText::FromString(MoveTemp(Code));
				})
				.IsReadOnly_Lambda([CanEdit] { return !CanEdit(); })
				.OnTextChanged_Lambda([Property, CanEdit](const FText& Text)
				{
					if (CanEdit()) Property->SetValue(Text.ToString());
				})
		];
	}
}

void FCodeStringCustomization::CustomizeHeader(TSharedRef<IPropertyHandle> Struct, FDetailWidgetRow& Row,
	IPropertyTypeCustomizationUtils&)
{
	const auto Code = Struct->GetChildHandle(GET_MEMBER_NAME_CHECKED(FCodeString, Code));
	if (!Code || !Code->IsValidHandle()) return;
	Row.NameContent()[Struct->CreatePropertyNameWidget()]
		.ValueContent().HAlign(HAlign_Fill).MinDesiredWidth(220.f).MaxDesiredWidth(TOptional<float>())[CodeProperty(Code.ToSharedRef())];
}

void FClingSnippetDetails::CustomizeDetails(IDetailLayoutBuilder& Layout)
{
	auto SetEditor = [&Layout](TSharedRef<IPropertyHandle> Handle, TSharedPtr<IPropertyHandle> Context)
	{
		if (auto* Row = Layout.EditDefaultProperty(Handle))
		{
			Row->CustomWidget()
				.NameContent()[Handle->CreatePropertyNameWidget()]
				.ValueContent().HAlign(HAlign_Fill).MinDesiredWidth(220.f).MaxDesiredWidth(TOptional<float>())[CodeProperty(Handle, Context)];
		}
	};
	if (Layout.GetBaseClass() && Layout.GetBaseClass()->IsChildOf(AMyTestInterpreter::StaticClass()))
	{
		auto Code = Layout.GetProperty(GET_MEMBER_NAME_CHECKED(AMyTestInterpreter, ProcessString));
		if (Code->IsValidHandle()) SetEditor(Code, nullptr);
		return;
	}

	auto Includes = Layout.GetProperty(GET_MEMBER_NAME_CHECKED(UK2Node_ExecuteCppScript, Includes));
	auto Snippet = Layout.GetProperty(GET_MEMBER_NAME_CHECKED(UK2Node_ExecuteCppScript, Snippet));
	if (!Includes->IsValidHandle() || !Snippet->IsValidHandle()) return;
	// This legacy placeholder used to proxy Snippet through a parent handle.
	// The node compiler consumes Includes and Snippet directly.
	Layout.HideProperty(Layout.GetProperty(GET_MEMBER_NAME_CHECKED(UK2Node_ExecuteCppScript, Code)));
	SetEditor(Includes, nullptr);
	SetEditor(Snippet, Includes);
}
