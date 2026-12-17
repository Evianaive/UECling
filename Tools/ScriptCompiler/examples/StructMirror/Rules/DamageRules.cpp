#include "DamageRules.h"
#include "Game/Combat/Damage.h"
#include "Game/UI/Damage.h"
#include "Game/Shared/Packet.h"

FCombatDamage ApplyRules(const FSharedPacket& Packet)
{
    FCombatDamage Hit = Packet.Hit;
    for (const FUIDamage& Display : Packet.Items)
    {
        Hit.Amount += Display.Count;
    }
    Hit.Amount *= 2;
    return Hit;
}
