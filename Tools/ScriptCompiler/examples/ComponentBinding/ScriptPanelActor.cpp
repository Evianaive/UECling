#include "ScriptPanelActor.h"
#include "Components/SphereComponent.h"

int32 AScriptPanelActor::ReadHitZone()
{
	// An empty component name would otherwise resolve to the root.
	if (HitZone.ComponentProperty.IsNone()) return -1;
	const auto* Zone = Cast<USphereComponent>(HitZone.GetComponent(this));
	return Zone ? FMath::RoundToInt(Zone->GetUnscaledSphereRadius()) : -1;
}

int32 AScriptPanelActor::ReadByTag()
{
	const auto* Zone = FindComponentByTag<USphereComponent>(TEXT("HitZone"));
	return Zone ? FMath::RoundToInt(Zone->GetUnscaledSphereRadius()) : -1;
}
