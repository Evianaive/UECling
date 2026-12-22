#include "ScriptPlayer.h"
#include "ScriptWeapon.h"

int32 AScriptPlayer::GetAttackBonus() const
{
	return Strength * 2;
}

int32 AScriptPlayer::Attack(AScriptWeapon* Weapon, int32 Bonus)
{
	if (!Weapon) return 0;
	Weapon->Power += 1;
	return Weapon->CalculateDamage(GetAttackBonus() + Bonus);
}
