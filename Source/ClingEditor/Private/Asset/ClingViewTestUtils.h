#pragma once

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Framework/Application/SlateApplication.h"
#include "ImageUtils.h"
#include "Misc/FileHelper.h"
#include "Widgets/SWindow.h"

namespace ClingViewTest
{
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
