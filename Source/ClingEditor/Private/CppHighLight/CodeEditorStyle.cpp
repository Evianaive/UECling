#include "CppHighLight/CodeEditorStyle.h"
#include "CppHighLight/SyntaxTextStyle.h"
#include "Brushes/SlateColorBrush.h"
#include "Brushes/SlateImageBrush.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"
#include "Styling/AppStyle.h"
#include "Styling/CoreStyle.h"
#include "Styling/SlateStyle.h"
#include "Styling/SlateStyleRegistry.h"

namespace
{
FTextBlockStyle MakeClingText(const FName Face)
{
	FTextBlockStyle Text;
	Text.SetFont(FCoreStyle::GetDefaultFontStyle(Face, 9));
	Text.SetColorAndOpacity(FLinearColor::White);
	Text.SetHighlightColor(FLinearColor(0.02f, 0.3f, 0.f));
	Text.SetHighlightShape(FSlateColorBrush(FLinearColor::White));
	return Text;
}

void SetClingSyntaxStyles(FSlateStyleSet& Styles)
{
	// Slate owns these copies. Never let a Slate shared pointer delete a settings property.
	const FSyntaxTextStyle& Syntax = FSyntaxTextStyle::GetSyntaxTextStyle();
	Styles.Set("SyntaxHighlight.CPP.Normal", Syntax.NormalTextStyle);
	Styles.Set("SyntaxHighlight.CPP.Operator", Syntax.OperatorTextStyle);
	Styles.Set("SyntaxHighlight.CPP.Keyword", Syntax.KeywordTextStyle);
	Styles.Set("SyntaxHighlight.CPP.String", Syntax.StringTextStyle);
	Styles.Set("SyntaxHighlight.CPP.Number", Syntax.NumberTextStyle);
	Styles.Set("SyntaxHighlight.CPP.Comment", Syntax.CommentTextStyle);
	Styles.Set("SyntaxHighlight.CPP.PreProcessorKeyword", Syntax.PreProcessorKeywordTextStyle);
	Styles.Set("SyntaxHighlight.CPP.Type", Syntax.TypeTextStyle);
	Styles.Set("SyntaxHighlight.CPP.Class", Syntax.ClassTextStyle);
	Styles.Set("SyntaxHighlight.CPP.Struct", Syntax.StructTextStyle);
	Styles.Set("SyntaxHighlight.CPP.Var", Syntax.VarTextStyle);
	Styles.Set("SyntaxHighlight.CPP.Enum", Syntax.EnumTextStyle);
	Styles.Set("SyntaxHighlight.CPP.Namespace", Syntax.NamespaceTextStyle);
	Styles.Set("SyntaxHighlight.CPP.Function", Syntax.FunctionTextStyle);
	Styles.Set("SyntaxHighlight.CPP.Template", Syntax.TemplateTextStyle);
}
}

FTextBlockStyle FClingCodeEditorStyle::NormalText = MakeClingText("Regular");
FTextBlockStyle FClingCodeEditorStyle::BoldText = MakeClingText("Bold");
TSharedPtr<FSlateStyleSet> FClingCodeEditorStyle::StyleSet;

const FName& FClingCodeEditorStyle::GetStyleSetName()
{
	static const FName Name(TEXT("ClingCodeEditor"));
	return Name;
}

void FClingCodeEditorStyle::Initialize()
{
	if (StyleSet) return;

	StyleSet = MakeShared<FSlateStyleSet>(GetStyleSetName());
	const auto Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	check(Plugin.IsValid());
	const FString Icons = Plugin->GetBaseDir() / TEXT("Resources/UI/ClingNotebook.svg");
	StyleSet->Set("ClassIcon.ClingNotebook", new FSlateVectorImageBrush(Icons, FVector2D(16)));
	StyleSet->Set("ClassThumbnail.ClingNotebook", new FSlateVectorImageBrush(Icons, FVector2D(64)));

	// Keep the existing style keys without shipping a second copy of engine artwork.
	auto Alias = [](const FName Key, const FName AppKey)
	{
		StyleSet->Set(Key, new FSlateBrush(*FAppStyle::GetBrush(AppKey)));
	};
	Alias("FClingCodeEditorStyle.TabIcon", "Icons.Edit");
	Alias("FClingCodeEditorStyle.Save", "Icons.Save");
	Alias("FClingCodeEditorStyle.Save.Small", "Icons.Save");
	Alias("FClingCodeEditorStyle.SaveAll", "Icons.Save");
	Alias("FClingCodeEditorStyle.SaveAll.Small", "Icons.Save");
	Alias("ProjectEditor.Icon.Project", "Icons.FolderClosed");
	Alias("ProjectEditor.Icon.Folder", "Icons.FolderClosed");
	Alias("ProjectEditor.Icon.File", "Icons.Edit");
	Alias("ProjectEditor.Icon.GenericFile", "Icons.Edit");
	StyleSet->Set("ProjectEditor.Border", new FSlateColorBrush(FLinearColor(0.048f, 0.048f, 0.048f)));
	StyleSet->Set("TextEditor.Border", new FSlateColorBrush(FLinearColor(0.02f, 0.02f, 0.02f)));
	StyleSet->Set("TextEditor.NormalText", NormalText);
	auto Box = FAppStyle::GetWidgetStyle<FEditableTextBoxStyle>("NormalEditableTextBox");
	StyleSet->Set("TextEditor.EditableTextBox", Box.SetTextStyle(NormalText));
	SetClingSyntaxStyles(*StyleSet);
	FSlateStyleRegistry::RegisterSlateStyle(*StyleSet);
}

void FClingCodeEditorStyle::Shutdown()
{
	if (!StyleSet) return;
	FSlateStyleRegistry::UnRegisterSlateStyle(GetStyleSetName());
	StyleSet.Reset();
}

const ISlateStyle& FClingCodeEditorStyle::Get()
{
	check(StyleSet);
	return *StyleSet;
}
