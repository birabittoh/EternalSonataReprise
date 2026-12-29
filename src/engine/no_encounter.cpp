// eternalsonata - Turns off encounters, or only the field enemies' chase.
//
// The field tick posts what the leader is near or touching to an event queue
// (docs/script-vm-notes.md, "Event records"). Dropping an enemy's events there
// keeps its script from noticing the leader or starting a battle.
//
// Boss fights gate the story, so with every encounter off they count as won
// instead: the battle native reports a win to the script without a battle.

#include "generated/eternalsonata_init.h"

#include <string>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include "enemy_system.h"
#include "overworld_system.h"

REXCVAR_DEFINE_STRING(encounter_suppression, "off", "Eternal Sonata",
                      "Field encounters to suppress: off (none), chase (enemies ignore the "
                      "party but touching one starts a battle) or all (boss fights count as "
                      "won)")
    .allowed({"off", "chase", "all"})
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REX_EXTERN(__imp__sub_821033C8);
REX_EXTERN(__imp__sub_820F7378);
REX_EXTERN(__imp__sub_820F7050);
REX_EXTERN(__imp__sub_820ED1B0);

namespace {

constexpr u32 kObjectList = 0x82440590u;
constexpr u32 kObjectId = 8u;
constexpr u32 kObjectFlags = 12u;
constexpr u32 kObjectModel = 16u;
constexpr u32 kKindEnemy = 4u;

constexpr u32 kEventNearFirst = 10u;
constexpr u32 kEventNearLast = 12u;
constexpr u32 kEventTouch = 13u;

constexpr u32 kEncounterSize = 80u;
constexpr u32 kEncounterFlags = 0x4Cu;       // bit 0: story battle
constexpr u32 kBattleResult = 0x8243C28Cu;   // script symbol 525
constexpr u32 kResultWon = 1u;

bool IsEnemy(u8* base, u32 object) {
  return (REX_LOAD_U32(object + kObjectFlags) & 0xFu) == kKindEnemy;
}

u32 FindEnemy(u8* base, u32 id) {
  for (u32 object = REX_LOAD_U32(kObjectList); object; object = REX_LOAD_U32(object)) {
    if (REX_LOAD_U16(object + kObjectId) == id)
      return IsEnemy(base, object) ? object : 0;
  }
  return 0;
}

bool IsStoryBattle(u8* base, u32 encounter) {
  u32 count = 0;
  const u32 table = eternalsonata::EnemyRecordTable(&count);
  if (encounter == 0 || encounter > count)
    return false;
  return REX_LOAD_U32(table + kEncounterSize * (encounter - 1) + kEncounterFlags) & 1u;
}

}  // namespace

// Posts an event: r3 type, r4 object id in the high half. Save points use the
// near events too, hence the enemy check.
REX_HOOK_RAW(sub_821033C8) {
  const u32 type = ctx.r3.u32;
  if (type >= kEventNearFirst && type <= kEventTouch) {
    const std::string& mode = REXCVAR_GET(encounter_suppression);
    if (type <= kEventNearLast ? mode != "off" : mode == "all") {
      const u32 enemy = FindEnemy(base, ctx.r4.u32 >> 16);
      // A boss's touch goes through, for its battle to be won below.
      const bool boss = enemy && type == kEventTouch &&
                        eternalsonata::IsBossModel(REX_LOAD_U32(enemy + kObjectModel));
      if (enemy && !boss) {
        ctx.r3.u64 = 0;
        return;
      }
    }
  }
  __imp__sub_821033C8(ctx, base);
}

// Chase step. sub_820F7050 is the wander step the game itself falls back to
// during the grace period after a battle.
REX_HOOK_RAW(sub_820F7378) {
  if (REXCVAR_GET(encounter_suppression) != "off" && IsEnemy(base, ctx.r3.u32)) {
    __imp__sub_820F7050(ctx, base);
    return;
  }
  __imp__sub_820F7378(ctx, base);
}

// Native 1137, start a battle: r3 points at the script's arguments, encounter
// first. The script reads the result as soon as this returns.
REX_HOOK_RAW(sub_820ED1B0) {
  if (REXCVAR_GET(encounter_suppression) == "all") {
    const u32 encounter = REX_LOAD_U32(ctx.r3.u32);
    if (IsStoryBattle(base, encounter)) {
      REXLOG_INFO("Encounter suppression: story battle {} counted as won", encounter);
      REX_STORE_U32(kBattleResult, kResultWon);
      ctx.r3.u64 = 0;
      return;
    }
  }
  __imp__sub_820ED1B0(ctx, base);
}
