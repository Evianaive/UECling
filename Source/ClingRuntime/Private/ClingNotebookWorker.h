#pragma once

#include "ClingNotebook.h"

namespace ClingNotebookWorker
{
ClingCoro::TClingTask<FClingCellCompilationResult> Run(
	TWeakObjectPtr<UClingNotebook> Notebook, FString AssetPath, FGuid CellId, FString Source);
void Shutdown();
}
