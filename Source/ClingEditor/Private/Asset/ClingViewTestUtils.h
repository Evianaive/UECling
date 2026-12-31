#pragma once

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Framework/Application/SlateApplication.h"
#include "ImageUtils.h"
#include "Layout/Children.h"
#include "Misc/FileHelper.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/STextBlock.h"

namespace ClingViewTest
{
inline TSharedPtr<SWidget> Find(const TSharedRef<SWidget>& Root, FName Type, FName Tag = NAME_None)
{
	if (Root->GetType() == Type && (Tag.IsNone() || Root->GetTag() == Tag)) return Root;
	FChildren* Children = Root->GetChildren();
	for (int32 I = 0; Children && I < Children->Num(); ++I)
		if (auto Found = Find(Children->GetChildAt(I), Type, Tag)) return Found;
	return nullptr;
}

// Scope to the hosted editor when asserting ownership, or to the entire view
// when exercising the same key sequence with both providers.
inline bool HasCompletionLabel(const TSharedRef<SWidget>& Node, const FString& Label, TSharedPtr<SWidget>* Found = nullptr)
{
	if (!Node->GetVisibility().IsVisible()) return false;
	if (Node->GetType() == TEXT("STextBlock") &&
		StaticCastSharedRef<STextBlock>(Node)->GetText().ToString() == Label)
	{
		if (Found) *Found = Node;
		return true;
	}
	if (auto* Children = Node->GetChildren())
		for (int32 I = 0; I < Children->Num(); ++I)
			if (HasCompletionLabel(Children->GetChildAt(I), Label, Found)) return true;
	return false;
}

inline bool Capture(const TSharedRef<SWidget>& Widget, const FString& ScreenshotDir, const TCHAR* File)
{
	auto& Slate = FSlateApplication::Get();
	auto Window = Slate.FindWidgetWindow(Widget);
	if (!Window) return false;
	Window->Resize(FVector2D(1340, 850));
	Slate.ForceRedrawWindow(Window.ToSharedRef());
	Slate.ForceRedrawWindow(Window.ToSharedRef());
	TArray<FColor> Pixels;
	FIntVector Size(0, 0, 0);
	if (!Slate.TakeScreenshot(Widget, Pixels, Size) || Size.X < 600 || Size.Y < 360) return false;
	TArray64<uint8> PNG;
	FImageUtils::PNGCompressImageArray(Size.X, Size.Y, Pixels, PNG);
	return FFileHelper::SaveArrayToFile(PNG, *(ScreenshotDir / File));
}
}
#endif
