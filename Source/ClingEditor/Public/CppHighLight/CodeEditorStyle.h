// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "Styling/SlateTypes.h"
#include "Templates/SharedPointer.h"

class ISlateStyle;

class CLINGEDITOR_API FClingCodeEditorStyle
{
public:

	static void Initialize();
	static void Shutdown();

	static const ISlateStyle& Get();

	static const FName& GetStyleSetName();

	static FTextBlockStyle NormalText;
	static FTextBlockStyle BoldText;
private:
	// Only the registered UECling style set owns its brushes.
	static TSharedPtr< class FSlateStyleSet > StyleSet;
};
