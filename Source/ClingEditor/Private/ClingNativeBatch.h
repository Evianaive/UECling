#pragma once

#include "ClingFileScriptWorkspace.h"

namespace ClingNativeBatch
{
ClingFileScripts::EReinstanceResult Apply(const ClingFileScripts::FNativeBatch& Batch, TFunctionRef<bool()> Install);
}
