#include "ScriptWeapon.h"
#include "ScriptPlayer.h"

int32 AScriptWeapon::CalculateDamage(int32 Bonus) const
{
	return Power + Bonus;
}

int32 AScriptWeapon::DamageFor(AScriptPlayer* Player)
{
	if (!Player) return 0;
	return CalculateDamage(Player->GetAttackBonus());
}
