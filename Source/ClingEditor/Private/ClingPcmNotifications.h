#pragma once

#include "CoreMinimal.h"

struct FToolMenuSection;

namespace ClingPcmNotifications
{
void Startup();
void Shutdown();
void AddMenuEntry(FToolMenuSection& Section);
}
