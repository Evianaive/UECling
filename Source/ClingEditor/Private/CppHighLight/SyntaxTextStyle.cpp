
#include "CppHighLight/SyntaxTextStyle.h"

#include "ClingEditorSetting.h"

const FSyntaxTextStyle& FSyntaxTextStyle::GetSyntaxTextStyle()
{
	return GetDefault<UClingEditorSetting>()->SyntaxTextStyle;
}
