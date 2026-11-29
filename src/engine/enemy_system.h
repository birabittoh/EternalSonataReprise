// eternalsonata - Enemy stats and the rebalance overrides, for mods.
//
// The public C ABI mods call is eternalsonata_enemy_api.h; this header is the
// small internal surface the rest of the exe needs.
#pragma once

#include <cstdint>

namespace rex {
class Runtime;
}  // namespace rex

namespace eternalsonata {

// Binds the enemy system to the runtime. Call once the runtime is live
// (OnPostSetup). Until then every API entry point answers "unavailable" and no
// override event is published (the events need the runtime's mod registry).
void BindEnemySystem(rex::Runtime* runtime);

// Reapplies the per-type overrides to every live enemy. Called once per guest
// frame from the render pump's present hook, i.e. on the guest main thread, so
// that an override set from a UI takes effect on the next frame. Cheap and a
// no-op when no battle is running or no override is set.
void EnemySystemTick();

// Scales one hit's damage by the attacking enemy's DAMAGE_PCT stat, which
// already folds in mod overrides and the player's multiplier.
int32_t ScaleEnemyDamage(uint32_t slot, int32_t damage);

// The 80 byte enemy records the battle reads (off_82024100, or the PS3's in
// PS3 mode; see ps3_enemies.cpp) and how many there are. Record n - 1 is
// encounter n: up to three slots of two alternative models (char* at +4, by
// slot then alternative), and the matching 1-based name ids as u16 at +28.
uint32_t EnemyRecordTable(uint32_t* count);

}  // namespace eternalsonata
