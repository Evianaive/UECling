#pragma once

#include "CoreMinimal.h"

/**
 * Fired on the game thread after a Script Blueprint document compile succeeds or fails.
 * Success means the new binding and document are committed. Failure leaves the old
 * binding in place. The initial async launch, discarded work, load and undo do not fire.
 * The job ID matches Compile Timeline. Filter by asset and remove your delegate when
 * your tool closes. Defer edits or new compiles until after this notification.
 */
namespace ClingScriptCompileEvents
{
	DECLARE_MULTICAST_DELEGATE_ThreeParams(FFinished, UObject*, bool, const FString&);
	CLINGEDITOR_API FFinished& OnFinished();
}
