// eternalsonata - Battle state: reading it, and forcing a win.
//
// The public C ABI is eternalsonata_battle_api.h and the guest layout every
// address here comes from is battle_layout.h. The short version:
//
//   * Everything hangs off the battle manager singleton dword_824D0440. The
//     two sides are separate record arrays with their own strides, and the
//     live unit counts are two bytes at byte_824D0720 / byte_824D0721.
//   * A party record carries the character id (1..10) and a raw {max, cur} HP
//     pair. An enemy record carries neither: what it exposes is a cached
//     current/max HP *ratio*, which is the field every "is this enemy still
//     up" check in the game reads, including the battle-over predicate.
//   * Whose turn it is comes from the actor descriptor at manager+533120, a
//     {kind, slot} pair, and each unit has its own small FSM whose state says
//     whether an action is mid-resolution.
//
// What was NOT found: the raw current/max HP dwords inside an enemy record.
// Three separate rounds of decompiling every function that touches
// unk_82539240 (damage application, AI target selection, the reward/transition
// handler) turned up plenty of readers of enemy state but never a write site
// for a plain "HP -= damage" pair, so forcing a win does not zero a raw HP
// field the way EternalSonataSetCharacterStats does for the party
// (party_system.cpp, kStatHp/kStatHpMax on the 48-byte stride UI stats table;
// that table has no enemy equivalent, being populated by sub_821E7898 from the
// character stat table keyed by a 1..10 character id, which does not exist for
// enemies). Writing the cached ratio instead is sound because it is the same
// field the game's own battle-over predicate reads; battle_layout.h lists the
// confirmed readers.
//
// ---------------------------------------------------------------------------
// How a win is forced from any turn
//
// The game's battle-over predicate, sub_821B7450, only looks at the enemies'
// HP while a party member is the acting unit, so zeroing them during an
// enemy's turn wedges the battle. ForceVictory therefore interrupts whatever
// is in progress, hands the turn to a living party member, and leaves the FSM
// on a state that polls sub_821AB1A0 with its end of battle delay already
// elapsed. The next tick then takes the game's own victory path.
// ---------------------------------------------------------------------------
//
// Threading: the exported entry points are called from mods, i.e. usually from
// the ImGui draw thread, where there is no guest ThreadState and a guest call
// crashes the game (see guest_main_thread.h). Every reader here is a plain
// guest-memory load and answers immediately; the one mutation is queued onto
// the guest main thread.

#include "generated/eternalsonata_init.h"

#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/memory/utils.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/mod_plugin.h>
#include <rex/system/mod_registry.h>

#include "battle_layout.h"
#include "battle_system.h"
#include "eternalsonata_battle_api.h"
#include "guest_main_thread.h"
#include "room_presence.h"

REXCVAR_DECLARE(bool, auto_parry);

namespace eternalsonata {
namespace {

// The battle intro's finisher, i.e. what the game's own skip button reaches.
// See battle_layout.h "Battle intro" for the phase machine around it.
REX_IMPORT(__imp__sub_821BB140, g_finish_battle_intro, u32(u32));

// Used by ForceVictory: every living unit back to idle, the attack objects and
// damage popups cleared, a unit marked as the acting one, and the camera swung
// onto the acting unit (camera, frames, 0, 0, 0, always use the turn's actor).
REX_IMPORT(__imp__sub_821A9508, g_return_units_to_idle, u32(u32));
REX_IMPORT(__imp__sub_821A9B20, g_clear_attack_objects, u32(u32));
REX_IMPORT(__imp__sub_821AA320, g_open_actor_turn, u32(u32, u32));
REX_IMPORT(__imp__sub_8219D568, g_aim_camera_at_actor, u32(u32, u32, u32, u32, u32, u32));

// The game's BTX text lookup: (block, index) -> guest char*. Enemy names come
// out of it exactly as sub_821ABE88 fetches them.
REX_IMPORT(__imp__sub_8223B780, g_lookup_text, u32(u32, u32));

// The scene graph transform accessors, keyed by node id. The same pair
// overworld_system.cpp drives for the field leader and the field camera; a
// battle unit's node id comes out of its record (battle_layout.h
// kPartySceneNodeOffset).
REX_IMPORT(__imp__sub_8217BF28, g_get_scene_position, u32(u32, u32, u32));
REX_IMPORT(__imp__sub_82178A88, g_set_scene_position,
           void(u32, u32, u32, u32, u32, u32));
REX_IMPORT(__imp__sub_8217BFA8, g_get_scene_rotation, u32(u32, u32, u32));
REX_IMPORT(__imp__sub_82178BB0, g_set_scene_rotation,
           void(u32, u32, u32, u32, u32, u32));
// The node's forward axis, pulled out of its world matrix. sub_82190438, the
// reaction-cone test, measures facing with this rather than with the euler
// triple above.
REX_IMPORT(__imp__sub_8217C368, g_get_scene_forward, u32(u32, u32, u32));
constexpr uint32_t kSceneManager = 0x824CF500u;

// Set in OnPostSetup. Null until then, which is what makes every entry point
// answer "unavailable" during boot rather than dereferencing nothing.
rex::Runtime* g_runtime = nullptr;

constexpr uint32_t kMagicTableAddr = 0x82015380u;
constexpr uint32_t kMagicStride = 12u;
constexpr uint32_t kMagicKindOffset = 4u;
constexpr uint32_t kPartyAbilityTableOffset = 80936u;
constexpr uint32_t kEnemyAbilityTableAddr = 0x82550E98u;
constexpr uint32_t kAbilityIdMax = 512u;
constexpr uint32_t kEchoDisplayObjectOffset = 533072u;
constexpr uint32_t kEchoCountOffset = 10224u;

uint32_t g_last_action_id = 0;
int g_last_action_strength = 0;
int g_last_action_flags = 0;
bool g_last_critical = false;

// Give up rather than retry forever if the battle never reaches its turn loop.
// At 60fps this is ~15s, which comfortably covers the setup and the intro.
constexpr int kMaxDeferredFrames = 900;

rex::memory::Memory* Mem() { return g_runtime ? g_runtime->memory() : nullptr; }

template <typename T>
T ReadGuest(uint32_t address, T fallback = T{}) {
  auto* memory = Mem();
  if (!memory) {
    return fallback;
  }
  auto* host = memory->TranslateVirtual<const uint8_t*>(address);
  return host ? rex::memory::load_and_swap<T>(host) : fallback;
}

uint8_t ReadGuestByte(uint32_t address) {
  auto* memory = Mem();
  if (!memory) {
    return 0;
  }
  auto* host = memory->TranslateVirtual<const uint8_t*>(address);
  return host ? *host : uint8_t{0};
}

void WriteGuest32(uint32_t address, uint32_t value) {
  auto* memory = Mem();
  if (!memory) {
    return;
  }
  auto* host = memory->TranslateVirtual<uint8_t*>(address);
  if (host) {
    rex::memory::store_and_swap<uint32_t>(host, value);
  }
}

// A battle is in progress and its memory is readable. Deliberately routed
// through RoomPresence rather than calling FsmStateIsInBattle here: it is the
// same read either way, and going through the one accessor keeps the overlay,
// the Discord state row and the party-edit gate from ever disagreeing about
// whether a battle is running.
bool Available() { return g_runtime != nullptr && GetRoomPresence().IsBattleActive(); }

int PartyCount() { return static_cast<int>(ReadGuestByte(battle::kPartyCountAddr)); }
int EnemyCount() { return static_cast<int>(ReadGuestByte(battle::kEnemyCountAddr)); }

// The acting unit's {kind, slot}, as ETERNALSONATA_BATTLE_ACTOR_* and a slot.
// sub_821980D0's null path reports kind 2 (nobody acting), so the missing
// links in the chain report the same thing rather than a made-up party turn.
struct Actor {
  int kind = ETERNALSONATA_BATTLE_ACTOR_NONE;
  int slot = -1;
};

Actor CurrentActor() {
  Actor actor;
  const uint32_t holder =
      ReadGuest<uint32_t>(battle::kManager + battle::kActorHolderOffset);
  if (holder == 0) {
    return actor;
  }
  const uint32_t descriptor = ReadGuest<uint32_t>(holder + battle::kActorDescriptorOffset);
  if (descriptor == 0) {
    return actor;
  }
  const uint32_t kind = ReadGuest<uint32_t>(descriptor);
  if (kind != battle::kActorKindParty && kind != battle::kActorKindEnemy) {
    return actor;
  }
  actor.kind = static_cast<int>(kind);
  actor.slot = static_cast<int>(ReadGuestByte(descriptor + 4));
  return actor;
}

// How `target` answered a hit from `source`: 0, or battle::kGuardOutcome*.
// Only an attack from the other side counts, since the fields keep their value
// for the rest of the turn.
int32_t GuardOutcome(const Actor& source, const Actor& target) {
  if (target.slot < 0 || source.kind == target.kind) {
    return 0;
  }
  if (target.kind == ETERNALSONATA_BATTLE_ACTOR_PARTY &&
      source.kind == ETERNALSONATA_BATTLE_ACTOR_ENEMY && target.slot < PartyCount()) {
    const uint32_t record = battle::PartyRecord(static_cast<uint32_t>(target.slot));
    if (ReadGuestByte(record + battle::kPartyGuardLatchOffset) == 0) {
      return 0;
    }
    return static_cast<int32_t>(ReadGuest<uint32_t>(record + battle::kPartyGuardOutcomeOffset));
  }
  if (target.kind == ETERNALSONATA_BATTLE_ACTOR_ENEMY &&
      source.kind == ETERNALSONATA_BATTLE_ACTOR_PARTY && target.slot < EnemyCount()) {
    return static_cast<int32_t>(ReadGuest<uint32_t>(
        battle::EnemyRecord(static_cast<uint32_t>(target.slot)) +
        battle::kEnemyGuardOutcomeOffset));
  }
  return 0;
}

// The per-unit FSM state for one side's slot, or the game's own "no such unit"
// sentinel. sub_821AA6D8 resolves these as a pointer table indexed by slot.
uint32_t UnitState(int kind, int slot) {
  if (slot < 0) {
    return battle::kUnitStateNone;
  }
  const uint32_t base = kind == ETERNALSONATA_BATTLE_ACTOR_PARTY ? battle::kUnitFsmPartyBase
                                                                 : battle::kUnitFsmEnemyBase;
  const uint32_t unit =
      ReadGuest<uint32_t>(battle::kManager + base + static_cast<uint32_t>(slot) * 4u);
  if (unit == 0) {
    return battle::kUnitStateNone;
  }
  return ReadGuest<uint32_t>(unit + battle::kUnitFsmStateOffset);
}

// The turn order entry of a living party member, the current actor's if it is
// one, or 0 when the whole party is down.
uint32_t LivingPartyTurnEntry() {
  const uint32_t holder = ReadGuest<uint32_t>(battle::kManager + battle::kActorHolderOffset);
  if (holder == 0) {
    return 0;
  }
  const auto is_living_party = [](uint32_t entry) {
    const uint32_t slot = ReadGuestByte(entry + 4);
    return ReadGuest<uint32_t>(entry) == battle::kActorKindParty &&
           slot < static_cast<uint32_t>(PartyCount()) &&
           ReadGuest<int32_t>(battle::PartyRecord(slot) + battle::kPartyHpCurOffset) > 0;
  };
  const uint32_t current = ReadGuest<uint32_t>(holder + battle::kActorDescriptorOffset);
  if (current != 0 && is_living_party(current)) {
    return current;
  }
  const uint32_t count = ReadGuestByte(holder);
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t entry = holder + battle::kTurnEntriesOffset + battle::kTurnEntryStride * i;
    if (is_living_party(entry)) {
      return entry;
    }
  }
  return 0;
}

bool IsEscaping() {
  return ReadGuestByte(battle::kManager + battle::kOutcomeCodeOffset) ==
         battle::kOutcomeCodeEscaped;
}

// True when a forced win would go through on the next battle tick.
bool CanWinNow() {
  return battle::FsmStateIsInTurnLoop(
             ReadGuest<uint32_t>(battle::kManager + battle::kFsmStateOffset)) &&
         !IsEscaping() && LivingPartyTurnEntry() != 0;
}

int32_t Clamp(int32_t value, int32_t lo, int32_t hi) {
  return value < lo ? lo : (value > hi ? hi : value);
}

// A plain dword write with none of KillAllEnemies' turn-order hazard: nothing
// reads party HP the way the battle-over predicate reads enemy HP, so there
// is nothing to wedge.
bool SetPartyHp(int slot, int32_t hp) {
  const int live = PartyCount();
  if (slot < 0 || slot >= live) {
    return false;
  }
  const uint32_t record = battle::PartyRecord(static_cast<uint32_t>(slot));
  const uint32_t hp_max = ReadGuest<uint32_t>(record + battle::kPartyHpMaxOffset);
  WriteGuest32(record + battle::kPartyHpCurOffset,
               static_cast<uint32_t>(Clamp(hp, 0, static_cast<int32_t>(hp_max))));
  return true;
}

// Keeps the raw counter and the cached ratio in the same invariant the game
// itself maintains (see FillUnit above).
bool SetEnemyHp(int slot, int32_t hp) {
  const int live = EnemyCount();
  if (slot < 0 || slot >= live) {
    return false;
  }
  const uint32_t record = battle::EnemyRecord(static_cast<uint32_t>(slot));
  const uint32_t part_index = ReadGuest<uint32_t>(record + battle::kEnemyPartIndexOffset);
  if (part_index >= battle::kEnemyPartCount) {
    return false;
  }
  const uint32_t part = battle::EnemyPart(static_cast<uint32_t>(slot), part_index);
  const uint32_t hp_max = ReadGuest<uint32_t>(part + battle::kEnemyHpMaxOffset);
  const int32_t clamped = Clamp(hp, 0, static_cast<int32_t>(hp_max));
  WriteGuest32(part + battle::kEnemyHpCurOffset, static_cast<uint32_t>(clamped));

  const float ratio = hp_max > 0 ? static_cast<float>(clamped) / static_cast<float>(hp_max) : 0.0f;
  uint32_t bits = 0;
  std::memcpy(&bits, &ratio, sizeof(bits));
  WriteGuest32(record + battle::kEnemyHpRatioOffset, bits);
  return true;
}

// --- Unit positions --------------------------------------------------------
//
// A unit's transform is not in its record; the record only holds a scene node
// id, and the transform lives in the scene graph the field also uses. So the
// reads and writes here are guest calls, not memory accesses, and both have to
// happen on the guest thread: the getter is sampled once per frame off the
// back of the FSM hook and cached, and the setter is queued.

struct UnitTransform {
  bool valid = false;
  EternalSonataBattlePosition position{};
  EternalSonataBattlePosition rotation{};
  EternalSonataBattlePosition forward{};
};

std::mutex g_position_mutex;
UnitTransform g_party_positions[ETERNALSONATA_BATTLE_MAX_PARTY];
UnitTransform g_enemy_positions[ETERNALSONATA_BATTLE_MAX_ENEMIES];
uint32_t g_position_scratch = 0;

uint32_t PositionScratch() {
  auto* kernel = rex::system::kernel_state();
  if (!kernel || !kernel->memory()) {
    return 0;
  }
  if (!g_position_scratch) {
    g_position_scratch = kernel->memory()->SystemHeapAlloc(16, 0x20);
  }
  return g_position_scratch;
}

// The scene node id for one unit, or 0. sub_821A9EA0 is the game's own
// accessor for exactly this.
uint32_t SceneNode(int kind, int slot) {
  const int live = kind == ETERNALSONATA_BATTLE_ACTOR_PARTY ? PartyCount() : EnemyCount();
  if (slot < 0 || slot >= live) {
    return 0;
  }
  const uint32_t address =
      kind == ETERNALSONATA_BATTLE_ACTOR_PARTY
          ? battle::PartyRecord(static_cast<uint32_t>(slot)) + battle::kPartySceneNodeOffset
          : battle::EnemyRecord(static_cast<uint32_t>(slot)) + battle::kEnemySceneNodeOffset;
  const uint32_t node = ReadGuest<uint32_t>(address);
  return node == 0xFFFFFFFFu ? 0 : node;
}

EternalSonataBattlePosition ReadScratchVector(const uint8_t* vec) {
  EternalSonataBattlePosition out{};
  out.x = rex::memory::load_and_swap<float>(vec);
  out.y = rex::memory::load_and_swap<float>(vec + 4);
  out.z = rex::memory::load_and_swap<float>(vec + 8);
  return out;
}

void WriteScratchVector(uint8_t* vec, const EternalSonataBattlePosition& value) {
  rex::memory::store_and_swap<float>(vec, value.x);
  rex::memory::store_and_swap<float>(vec + 4, value.y);
  rex::memory::store_and_swap<float>(vec + 8, value.z);
}

void PollPositionSide(int kind, UnitTransform* out, int capacity) {
  const uint32_t scratch = PositionScratch();
  auto* memory = Mem();
  for (int slot = 0; slot < capacity; ++slot) {
    const uint32_t node = scratch && memory ? SceneNode(kind, slot) : 0;
    if (!node) {
      std::lock_guard<std::mutex> lock(g_position_mutex);
      out[slot].valid = false;
      continue;
    }
    const auto* vec = memory->TranslateVirtual<const uint8_t*>(scratch);
    if (!vec) {
      continue;
    }
    UnitTransform now;
    now.valid = true;
    g_get_scene_position(scratch, kSceneManager, node);
    now.position = ReadScratchVector(vec);
    g_get_scene_rotation(scratch, kSceneManager, node);
    now.rotation = ReadScratchVector(vec);
    g_get_scene_forward(scratch, kSceneManager, node);
    now.forward = ReadScratchVector(vec);
    std::lock_guard<std::mutex> lock(g_position_mutex);
    out[slot] = now;
  }
}

void PollUnitPositions() {
  PollPositionSide(ETERNALSONATA_BATTLE_ACTOR_PARTY, g_party_positions,
                   ETERNALSONATA_BATTLE_MAX_PARTY);
  PollPositionSide(ETERNALSONATA_BATTLE_ACTOR_ENEMY, g_enemy_positions,
                   ETERNALSONATA_BATTLE_MAX_ENEMIES);
}

void ForgetUnitPositions() {
  std::lock_guard<std::mutex> lock(g_position_mutex);
  for (auto& entry : g_party_positions) {
    entry.valid = false;
  }
  for (auto& entry : g_enemy_positions) {
    entry.valid = false;
  }
}

// `rotate` picks which of the node's two transforms this writes; the cached
// snapshot is updated to match so a caller reading back in the same frame does
// not see the pre-write value.
void SetUnitTransformOnGuestThread(int kind, int slot,
                                   EternalSonataBattlePosition value, bool rotate) {
  if (!Available()) {
    return;
  }
  const uint32_t node = SceneNode(kind, slot);
  const uint32_t scratch = PositionScratch();
  auto* memory = Mem();
  if (!node || !scratch || !memory) {
    return;
  }
  auto* vec = memory->TranslateVirtual<uint8_t*>(scratch);
  if (!vec) {
    return;
  }
  WriteScratchVector(vec, value);
  if (rotate) {
    g_set_scene_rotation(kSceneManager, node, scratch, 0, 0, 0xFFFFFFFFu);
  } else {
    g_set_scene_position(kSceneManager, node, scratch, 0, 0, 0xFFFFFFFFu);
  }
  std::lock_guard<std::mutex> lock(g_position_mutex);
  UnitTransform* entry = nullptr;
  if (kind == ETERNALSONATA_BATTLE_ACTOR_PARTY && slot < ETERNALSONATA_BATTLE_MAX_PARTY) {
    entry = &g_party_positions[slot];
  } else if (kind == ETERNALSONATA_BATTLE_ACTOR_ENEMY && slot < ETERNALSONATA_BATTLE_MAX_ENEMIES) {
    entry = &g_enemy_positions[slot];
  }
  if (!entry) {
    return;
  }
  entry->valid = true;
  if (rotate) {
    entry->rotation = value;
  } else {
    entry->position = value;
  }
}

void KillAllEnemies() {
  const int live = EnemyCount();
  for (int i = 0; i < live; ++i) {
    SetEnemyHp(i, 0);
  }
}

uint32_t FsmState() { return ReadGuest<uint32_t>(battle::kManager + battle::kFsmStateOffset); }

// True when the current turn can be skipped: the FSM is in state 12
// (gameplay) and someone is acting.
bool CanSkipTurn() {
  if (FsmState() != battle::kFsmStateTurn) {
    return false;
  }
  const Actor actor = CurrentActor();
  return actor.kind != ETERNALSONATA_BATTLE_ACTOR_NONE;
}

// Drops the hits still queued by an interrupted attack, as turn setup (state 6)
// does, so none of them lands during the victory.
void ClearPendingHits() {
  auto* memory = Mem();
  for (const uint32_t offset : {battle::kHitQueueAPtrOffset, battle::kHitQueueBPtrOffset}) {
    const uint32_t queue = ReadGuest<uint32_t>(battle::kManager + offset);
    if (!memory || queue == 0) {
      continue;
    }
    for (uint32_t i = 0; i < battle::kHitQueueCount; ++i) {
      const uint32_t hit = queue + battle::kHitStride * i;
      std::memset(memory->TranslateVirtual<uint8_t*>(hit), 0, battle::kHitStride);
      WriteGuest32(hit + battle::kHitIdOffset, 0xFFFFFFFFu);
    }
  }
}

// Ends the battle as won from any point of the turn loop.
void ForceVictory(uint32_t turn_entry) {
  // Before the kill: the idle reset skips units at 0 HP.
  g_return_units_to_idle(battle::kManager);
  g_clear_attack_objects(battle::kManager);
  ClearPendingHits();
  KillAllEnemies();

  const uint32_t holder = ReadGuest<uint32_t>(battle::kManager + battle::kActorHolderOffset);
  WriteGuest32(holder + battle::kActorDescriptorOffset, turn_entry);
  // The victory line is spoken by whoever is marked as acting.
  g_open_actor_turn(battle::kManager, turn_entry);
  if (const uint32_t camera =
          ReadGuest<uint32_t>(battle::kManager + battle::kCameraPtrOffset)) {
    g_aim_camera_at_actor(camera, battle::kTurnCameraFrames, 0, 0, 0, 1);
  }

  WriteGuest32(battle::kManager + battle::kOutcomeDelayOffset,
               std::bit_cast<uint32_t>(battle::kOutcomeDelayMax));
  WriteGuest32(battle::kManager + battle::kFsmStateOffset, battle::kFsmStateTurnEnd);
}

void WinBattleOnGuestThread(int frames_waited) {
  // The battle may have ended on its own while the request was pending.
  if (!Available() || FsmState() >= battle::kFsmStateOutcome) {
    return;
  }
  if (battle::FsmStateIsInTurnLoop(FsmState())) {
    if (CanWinNow()) {
      ForceVictory(LivingPartyTurnEntry());
    }
    return;
  }
  if (FsmState() == battle::kFsmStateIntro) {
    g_finish_battle_intro(battle::IntroObject());
  }
  if (frames_waited < kMaxDeferredFrames) {
    PostToGuestMainThread([frames_waited] { WinBattleOnGuestThread(frames_waited + 1); });
  }
}

// The current actor's action-timer object, or 0 between turns / before one
// has ever been set up. See battle_layout.h "Turn timers".
uint32_t ActionTimerObject() {
  return ReadGuest<uint32_t>(battle::kManager + battle::kActionTimerObjectPtrOffset);
}

// See battle_layout.h "Wrap-up screens".
void FillWrapUp(EternalSonataBattleState* out) {
  out->levelup_slot = -1;
  const uint32_t state = ReadGuest<uint32_t>(battle::kManager + battle::kFsmStateOffset);
  if (state == battle::kFsmStateEndOfBattle) {
    const uint32_t panel = ReadGuest<uint32_t>(battle::kManager + battle::kResultsPanelPtrOffset);
    out->results_settled =
        panel && ReadGuest<uint32_t>(panel + battle::kResultsPanelPhaseOffset) == battle::kResultsPanelSettled;
  } else if (state == battle::kFsmStateLevelUp) {
    const uint32_t levelup = ReadGuest<uint32_t>(battle::kManager + battle::kLevelUpPtrOffset);
    const uint32_t sub = levelup ? ReadGuest<uint32_t>(levelup + battle::kLevelUpSubStateOffset) : 0;
    const uint32_t page = levelup ? ReadGuest<uint32_t>(levelup) : 0;
    if (page && sub >= battle::kLevelUpWaitSlot0 && (sub - battle::kLevelUpWaitSlot0) % battle::kLevelUpWaitStride == 0 &&
        ReadGuest<uint32_t>(page + battle::kLevelUpPagePhaseOffset) == battle::kLevelUpPageSettled &&
        std::bit_cast<float>(ReadGuest<uint32_t>(page + battle::kLevelUpPageLockOffset)) <= 0.0f) {
      const uint32_t slot = (sub - battle::kLevelUpWaitSlot0) / battle::kLevelUpWaitStride;
      if (slot < 3) out->levelup_slot = static_cast<int32_t>(slot);
    }
  }
}

void FillTimers(EternalSonataBattleState* out) {
  out->command_timer_active = 0;
  out->command_timer_ticks = -1;
  out->turn_end_mode = 0;
  out->turn_end_ticks = -1;

  const uint32_t timer_obj = ActionTimerObject();
  if (timer_obj == 0) {
    return;
  }
  const uint32_t mode = ReadGuest<uint32_t>(timer_obj + battle::kCommandTimerModeOffset);
  out->command_timer_active = (mode == battle::kCommandTimerModeArmed) ? 1 : 0;
  out->command_timer_ticks =
      static_cast<int32_t>(ReadGuest<uint32_t>(timer_obj + battle::kCommandTimerRemainingOffset));
  out->turn_end_mode =
      static_cast<int32_t>(ReadGuest<uint32_t>(timer_obj + battle::kTurnEndModeOffset));
  out->turn_end_ticks =
      static_cast<int32_t>(ReadGuest<uint32_t>(timer_obj + battle::kTurnEndCounterOffset));
}

// --- Enemy names ---------------------------------------------------------
//
// Resolving one means calling the guest's text lookup, which needs a guest
// ThreadState the ImGui thread does not have (see guest_main_thread.h). So a
// name cannot be produced on demand for a caller that is drawing.
//
// Instead the first request for an unseen name id queues the lookup and
// answers "" for that frame; from the next frame on the cached string is
// returned immediately. A UI polling every frame therefore shows the name one
// frame late and never blocks, and repeat requests cost a map probe.
//
// Keyed by name id rather than by slot, so two of the same monster share one
// entry and a name survives the enemy dying or the record being reused.
std::mutex g_name_mutex;
std::unordered_map<uint32_t, std::string> g_enemy_names;
std::unordered_set<uint32_t> g_enemy_names_pending;

// Reads a NUL-terminated guest string. The game's text is single-byte
// (CP1252/Latin-1), not UTF-8, exactly as EternalSonataSetCharacterName
// documents for the party side; the bytes are passed through unchanged.
std::string ReadGuestString(uint32_t address, size_t max_length = 128) {
  auto* memory = Mem();
  if (!memory || address == 0) {
    return std::string();
  }
  const auto* host = memory->TranslateVirtual<const char*>(address);
  if (!host) {
    return std::string();
  }
  size_t length = 0;
  while (length < max_length && host[length] != '\0') {
    ++length;
  }
  return std::string(host, length);
}

void ResolveEnemyNameOnGuestThread(uint32_t name_id) {
  // Name ids are 1-based; the lookup takes index - 1.
  const std::string name = ReadGuestString(
      g_lookup_text(battle::kEnemyNameBtxBlock, name_id - 1u));
  std::lock_guard<std::mutex> lock(g_name_mutex);
  g_enemy_names_pending.erase(name_id);
  // Cache even an empty result: an id the text block has nothing for would
  // otherwise re-queue a guest call every single frame, forever.
  g_enemy_names.emplace(name_id, name);
}

// Never null. Returns "" while the lookup is still queued.
const char* EnemyNameFor(uint32_t name_id) {
  if (name_id == 0) {
    return "";
  }
  std::lock_guard<std::mutex> lock(g_name_mutex);
  const auto it = g_enemy_names.find(name_id);
  if (it != g_enemy_names.end()) {
    // unordered_map is node-based, so this stays valid as the map grows.
    return it->second.c_str();
  }
  if (g_enemy_names_pending.insert(name_id).second) {
    PostToGuestMainThread([name_id] { ResolveEnemyNameOnGuestThread(name_id); });
  }
  return "";
}

// Ends the intro on the spot, from whichever phase it is in.
//
// An earlier version waited for the intro object to reach its final phase,
// on the reasoning that that is the only phase the game's own skip button is
// live in. That made the skip useless: the phases are not a one-shot sequence
// but one pass per speaker, so waiting for the last phase meant sitting
// through the enemies' lines and camera work in full and only cutting the
// party's half. Reported 2026-08-19.
//
// Skipping from any phase is safe because sub_821BB140 does not just stop
// whatever the current phase started. Its first act is sub_821A9508, which
// walks every live unit on BOTH sides and calls the unit's own FSM vtable
// slot 4 to put it back to idle (state 26 -> 27, 35 -> 36, anything else
// -> 8). So the enemy-side animations a mid-intro skip interrupts are torn
// down by the same routine that tears down the party-side ones, and the rest
// of sub_821BB140 (camera reset, unit repositioning, sub_821BA360) does not
// care which phase it was called from.
//
// The one thing it does not do is stop an in-flight voice line, which will
// play out over the start of the battle. That is not a regression: the game's
// own skip button does not stop one either.
void SkipIntroOnGuestThread() {
  // The intro may have ended on its own while the request was queued.
  if (!Available() || FsmState() != battle::kFsmStateIntro) {
    return;
  }
  // The call site passes the object in r3 even though the routine works off
  // globals; match it rather than invent a different calling convention.
  g_finish_battle_intro(battle::IntroObject());
}

// Fills one side's unit. Returns false if the slot is past the live count.
bool FillUnit(int kind, int slot, EternalSonataBattleUnit* out) {
  const int live = kind == ETERNALSONATA_BATTLE_ACTOR_PARTY ? PartyCount() : EnemyCount();
  if (slot < 0 || slot >= live) {
    return false;
  }

  std::memset(out, 0, sizeof(*out));
  out->slot = slot;
  out->level = -1;
  out->hp = -1;
  out->hp_max = -1;
  out->hp_ratio = -1.0f;

  const uint32_t state = UnitState(kind, slot);
  out->unit_state = static_cast<int32_t>(state);
  out->resolving = battle::UnitIsResolvingAction(state) ? 1 : 0;

  const Actor actor = CurrentActor();
  out->acting = (actor.kind == kind && actor.slot == slot) ? 1 : 0;

  if (kind == ETERNALSONATA_BATTLE_ACTOR_PARTY) {
    const uint32_t record = battle::PartyRecord(static_cast<uint32_t>(slot));
    out->status_mask =
        static_cast<int32_t>(ReadGuest<uint32_t>(record + battle::kPartyStatusMaskOffset));
    out->character =
        static_cast<int32_t>(ReadGuest<uint32_t>(record + battle::kPartyCharacterIdOffset));
    out->level = static_cast<int32_t>(ReadGuest<uint32_t>(record + battle::kPartyLevelOffset));
    out->hp = static_cast<int32_t>(ReadGuest<uint32_t>(record + battle::kPartyHpCurOffset));
    out->hp_max = static_cast<int32_t>(ReadGuest<uint32_t>(record + battle::kPartyHpMaxOffset));
    out->alive = out->hp > 0 ? 1 : 0;
    // The party side has no cached ratio in guest memory, but that is the
    // game's storage detail, not something a caller should have to know: it
    // computes the same quotient on demand itself (sub_821A9BE0), so do that
    // here rather than hand back a sentinel every consumer has to branch on.
    if (out->hp_max > 0) {
      out->hp_ratio = static_cast<float>(out->hp) / static_cast<float>(out->hp_max);
    }
  } else {
    const uint32_t record = battle::EnemyRecord(static_cast<uint32_t>(slot));
    out->status_mask =
        static_cast<int32_t>(ReadGuest<uint32_t>(record + battle::kEnemyStatusMaskOffset));
    const uint32_t bits = ReadGuest<uint32_t>(record + battle::kEnemyHpRatioOffset);
    float ratio = 0.0f;
    std::memcpy(&ratio, &bits, sizeof(ratio));
    out->hp_ratio = ratio;
    out->alive = ratio > 0.0f ? 1 : 0;
    out->flags = static_cast<int32_t>(ReadGuest<uint32_t>(record + battle::kEnemyFlagsOffset));

    // The stats live in whichever part record is live, so a bad index would
    // read outside the record entirely; leave the fields at "unknown" rather
    // than report whatever is there.
    const uint32_t part_index = ReadGuest<uint32_t>(record + battle::kEnemyPartIndexOffset);
    if (part_index < battle::kEnemyPartCount) {
      const uint32_t part = battle::EnemyPart(static_cast<uint32_t>(slot), part_index);
      out->name_id = ReadGuest<uint16_t>(part + battle::kEnemyNameIdOffset);
      out->level = static_cast<int16_t>(ReadGuest<uint16_t>(part + battle::kEnemyLevelOffset));
      out->hp = static_cast<int32_t>(ReadGuest<uint32_t>(part + battle::kEnemyHpCurOffset));
      out->hp_max = static_cast<int32_t>(ReadGuest<uint32_t>(part + battle::kEnemyHpMaxOffset));
    }
  }
  return true;
}

int LightStateFor(int kind, int slot, uint32_t ability) {
  if (kind == ETERNALSONATA_BATTLE_ACTOR_ENEMY && slot >= 0 && slot < EnemyCount()) {
    const uint32_t record = battle::EnemyRecord(static_cast<uint32_t>(slot));
    const uint32_t part_index = ReadGuest<uint32_t>(record + battle::kEnemyPartIndexOffset);
    if (part_index < battle::kEnemyPartCount) {
      const uint32_t flags = ReadGuest<uint32_t>(
          battle::EnemyPart(static_cast<uint32_t>(slot), part_index) +
          battle::kEnemyFlagBitsOffset);
      return (flags & (1u << 17)) ? ETERNALSONATA_BATTLE_DARK
                                  : ETERNALSONATA_BATTLE_LIGHT;
    }
  }
  if (kind == ETERNALSONATA_BATTLE_ACTOR_PARTY && ability > 0 && ability <= 512) {
    const uint16_t magic_kind = ReadGuest<uint16_t>(
        kMagicTableAddr + (ability - 1u) * kMagicStride + kMagicKindOffset);
    if (magic_kind == 2) {
      return ETERNALSONATA_BATTLE_LIGHT;
    }
    if (magic_kind == 3) {
      return ETERNALSONATA_BATTLE_DARK;
    }
  }
  return ETERNALSONATA_BATTLE_LIGHT_UNKNOWN;
}

int CharacterFor(const Actor& actor) {
  if (actor.kind != ETERNALSONATA_BATTLE_ACTOR_PARTY || actor.slot < 0 ||
      actor.slot >= PartyCount()) {
    return 0;
  }
  return static_cast<int32_t>(ReadGuest<uint32_t>(
      battle::PartyRecord(static_cast<uint32_t>(actor.slot)) +
      battle::kPartyCharacterIdOffset));
}

int AbilityStrength() {
  const uint32_t object =
      ReadGuest<uint32_t>(battle::kManager + kEchoDisplayObjectOffset);
  return object ? static_cast<int>(ReadGuest<uint32_t>(object + kEchoCountOffset)) : 0;
}

void PublishBattleAction(const char* name, uint32_t id, uint32_t action,
                         uint32_t light_ability) {
  if (!Available() || !g_runtime || !g_runtime->mod_registry()) {
    return;
  }
  const Actor actor = CurrentActor();
  if (actor.kind == ETERNALSONATA_BATTLE_ACTOR_NONE) {
    return;
  }
  EternalSonataBattleAction event{};
  event.actor_kind = actor.kind;
  event.actor_slot = actor.slot;
  event.action_id = static_cast<int32_t>(id);
  event.light_state = LightStateFor(actor.kind, actor.slot, light_ability);
  event.range = ETERNALSONATA_BATTLE_RANGE_UNKNOWN;
  event.distance = -1.0f;
  event.character = CharacterFor(actor);
  event.ability_strength = AbilityStrength();
  event.harmony_chain = action == 10 ? 1 : 0;
  event.counterattack = action == 14 || action == 18 ? 1 : 0;
  g_last_action_id = id;
  g_last_action_strength = event.ability_strength;
  g_last_action_flags = event.harmony_chain
                            ? ETERNALSONATA_BATTLE_EFFECT_HARMONY_CHAIN
                            : event.counterattack
                                  ? ETERNALSONATA_BATTLE_EFFECT_COUNTERATTACK
                                  : 0;
  rex::system::ModRegistry::EventPayload payload;
  payload.u64 = id;
  payload.f64 = event.distance;
  payload.bytes = std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(&event), sizeof(event));
  g_runtime->mod_registry()->Publish(name, payload);
  if (event.harmony_chain) {
    g_runtime->mod_registry()->Publish(ETERNALSONATA_BATTLE_EVENT_HARMONY_CHAIN, payload);
  }
  if (event.counterattack) {
    g_runtime->mod_registry()->Publish(ETERNALSONATA_BATTLE_EVENT_COUNTERATTACK, payload);
  }
}

void PublishBattleEffect(int target_kind, int target_slot, int signed_amount) {
  if (!Available() || !g_runtime || !g_runtime->mod_registry()) {
    return;
  }
  const Actor source = CurrentActor();
  const Actor target{target_kind, target_slot};
  const int32_t guard = signed_amount >= 0 ? GuardOutcome(source, target) : 0;
  const bool parried =
      guard == battle::kGuardOutcomeGuard || guard == battle::kGuardOutcomeCounter;
  if (signed_amount == 0 && !parried) {
    g_last_critical = false;
    return;
  }
  EternalSonataBattleEffect event{};
  event.source_kind = source.kind;
  event.source_slot = source.slot;
  event.source_character = CharacterFor(source);
  event.target_kind = target.kind;
  event.target_slot = target.slot;
  event.target_character = CharacterFor(target);
  event.action_id = static_cast<int32_t>(g_last_action_id);
  event.amount = signed_amount < 0 ? -signed_amount : signed_amount;
  event.flags = g_last_action_flags;
  event.ability_strength = g_last_action_strength;
  if (g_last_critical) {
    event.flags |= ETERNALSONATA_BATTLE_EFFECT_CRITICAL;
  }
  if (parried) {
    event.flags |= ETERNALSONATA_BATTLE_EFFECT_PARRIED;
  }
  if (guard == battle::kGuardOutcomeCounter) {
    event.flags |= ETERNALSONATA_BATTLE_EFFECT_COUNTERED;
  }
  rex::system::ModRegistry::EventPayload payload;
  payload.u64 = static_cast<uint64_t>(event.amount);
  payload.f64 = static_cast<double>(event.amount);
  payload.bytes = std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(&event), sizeof(event));
  if (signed_amount != 0) {
    g_runtime->mod_registry()->Publish(
        signed_amount > 0 ? ETERNALSONATA_BATTLE_EVENT_DAMAGE
                          : ETERNALSONATA_BATTLE_EVENT_HEAL,
        payload);
  }
  if (event.flags & ETERNALSONATA_BATTLE_EFFECT_CRITICAL) {
    g_runtime->mod_registry()->Publish(ETERNALSONATA_BATTLE_EVENT_CRITICAL, payload);
  }
  if (event.flags & ETERNALSONATA_BATTLE_EFFECT_PARRIED) {
    g_runtime->mod_registry()->Publish(ETERNALSONATA_BATTLE_EVENT_PARRY, payload);
  }
  g_last_critical = false;
}

// --- Per-unit condition watch --------------------------------------------
//
// Statuses, buffs and deaths are all reported by sampling rather than by
// hooking the routines that cause them. The apply and clear paths are clean
// enough to hook (sub_8218CEF8 / sub_8218D140), but the expiry passes, the
// stat buffs and death itself each land somewhere different, and several of
// them only reach the fields through a register-passed unit descriptor that
// would have to be decoded by hand. Reading the fields the game has already
// settled on costs a few dozen loads a frame and cannot disagree with what
// EternalSonataGetBattlePartyUnit reports, because it is the same read.
//
// The cost is attribution: a sampled change knows the frame it happened on,
// not the ability that caused it. See EternalSonataBattleStatus::source_kind.
struct UnitWatch {
  bool valid = false;
  // Party: character id. Enemy: name id, which also moves when a boss changes
  // form, and a form change swaps in a whole new stat block. A slot whose
  // identity changed is re-baselined instead of being diffed against a unit
  // that is no longer there.
  int32_t identity = 0;
  uint32_t status_mask = 0;
  int32_t alive = 0;
  int32_t stats[3] = {0, 0, 0};
};

UnitWatch g_party_watch[ETERNALSONATA_BATTLE_MAX_PARTY];
UnitWatch g_enemy_watch[ETERNALSONATA_BATTLE_MAX_ENEMIES];

// The live buffable stats, in ETERNALSONATA_BATTLE_STAT_* order. Both sides
// store them as 16-bit; the enemy's are inside the live part record, so an
// out-of-range part index leaves the sample untouched rather than reading
// outside the record.
void ReadUnitStats(int kind, int slot, int32_t* out) {
  if (kind == ETERNALSONATA_BATTLE_ACTOR_PARTY) {
    const uint32_t record = battle::PartyRecord(static_cast<uint32_t>(slot));
    out[ETERNALSONATA_BATTLE_STAT_ATTACK] =
        ReadGuest<uint16_t>(record + battle::kPartyAttackOffset);
    out[ETERNALSONATA_BATTLE_STAT_DEFENSE] =
        ReadGuest<uint16_t>(record + battle::kPartyDefenseOffset);
    out[ETERNALSONATA_BATTLE_STAT_SPEED] =
        ReadGuest<uint16_t>(record + battle::kPartySpeedOffset);
    return;
  }
  const uint32_t record = battle::EnemyRecord(static_cast<uint32_t>(slot));
  const uint32_t part_index = ReadGuest<uint32_t>(record + battle::kEnemyPartIndexOffset);
  if (part_index >= battle::kEnemyPartCount) {
    return;
  }
  const uint32_t part = battle::EnemyPart(static_cast<uint32_t>(slot), part_index);
  out[ETERNALSONATA_BATTLE_STAT_ATTACK] =
      static_cast<int16_t>(ReadGuest<uint16_t>(part + battle::kEnemyAttackOffset));
  out[ETERNALSONATA_BATTLE_STAT_DEFENSE] =
      static_cast<int16_t>(ReadGuest<uint16_t>(part + battle::kEnemyDefenseOffset));
  out[ETERNALSONATA_BATTLE_STAT_SPEED] =
      static_cast<int16_t>(ReadGuest<uint16_t>(part + battle::kEnemySpeedOffset));
}

uint32_t ReadStatusMask(int kind, int slot) {
  if (kind == ETERNALSONATA_BATTLE_ACTOR_PARTY) {
    return ReadGuest<uint32_t>(battle::PartyRecord(static_cast<uint32_t>(slot)) +
                               battle::kPartyStatusMaskOffset);
  }
  return ReadGuest<uint32_t>(battle::EnemyRecord(static_cast<uint32_t>(slot)) +
                             battle::kEnemyStatusMaskOffset);
}

template <typename T>
void PublishStruct(const char* name, const T& event, uint64_t u64, double f64) {
  rex::system::ModRegistry::EventPayload payload;
  payload.u64 = u64;
  payload.f64 = f64;
  payload.bytes = std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(&event), sizeof(event));
  g_runtime->mod_registry()->Publish(name, payload);
}

void PublishUnitChanges(int kind, int slot, const UnitWatch& before,
                        const UnitWatch& now, const EternalSonataBattleUnit& unit) {
  const Actor source = CurrentActor();
  const int32_t target_character =
      kind == ETERNALSONATA_BATTLE_ACTOR_PARTY ? unit.character : 0;

  if (before.alive != now.alive) {
    EternalSonataBattleDown event{};
    event.target_kind = kind;
    event.target_slot = slot;
    event.target_character = target_character;
    event.hp = unit.hp;
    event.hp_max = unit.hp_max;
    event.status_mask = static_cast<int32_t>(now.status_mask);
    event.source_kind = source.kind;
    event.source_slot = source.slot;
    event.source_character = CharacterFor(source);
    PublishStruct(now.alive ? ETERNALSONATA_BATTLE_EVENT_REVIVED
                            : ETERNALSONATA_BATTLE_EVENT_DOWN,
                  event, static_cast<uint64_t>(slot),
                  static_cast<double>(unit.hp));
  }

  const uint32_t changed = before.status_mask ^ now.status_mask;
  for (uint32_t id = 0; changed && id < battle::kStatusIdCount; ++id) {
    if ((changed & (1u << id)) == 0) {
      continue;
    }
    const bool gained = (now.status_mask & (1u << id)) != 0;
    EternalSonataBattleStatus event{};
    event.target_kind = kind;
    event.target_slot = slot;
    event.target_character = target_character;
    event.status = static_cast<int32_t>(id);
    event.status_mask = static_cast<int32_t>(now.status_mask);
    event.gained = gained ? 1 : 0;
    event.source_kind = source.kind;
    event.source_slot = source.slot;
    event.source_character = CharacterFor(source);
    PublishStruct(gained ? ETERNALSONATA_BATTLE_EVENT_STATUS_GAINED
                         : ETERNALSONATA_BATTLE_EVENT_STATUS_LOST,
                  event, id, 0.0);
  }

  for (int stat = 0; stat < 3; ++stat) {
    if (before.stats[stat] == now.stats[stat]) {
      continue;
    }
    EternalSonataBattleStatChange event{};
    event.target_kind = kind;
    event.target_slot = slot;
    event.target_character = target_character;
    event.stat = stat;
    event.previous = before.stats[stat];
    event.current = now.stats[stat];
    event.delta = now.stats[stat] - before.stats[stat];
    event.source_kind = source.kind;
    event.source_slot = source.slot;
    event.source_character = CharacterFor(source);
    PublishStruct(ETERNALSONATA_BATTLE_EVENT_STAT_CHANGED, event,
                  static_cast<uint64_t>(stat), static_cast<double>(event.delta));
  }
}

void PollSide(int kind, UnitWatch* watch, int capacity) {
  const int live = kind == ETERNALSONATA_BATTLE_ACTOR_PARTY ? PartyCount() : EnemyCount();
  for (int slot = 0; slot < capacity; ++slot) {
    EternalSonataBattleUnit unit{};
    if (slot >= live || !FillUnit(kind, slot, &unit)) {
      watch[slot].valid = false;
      continue;
    }
    UnitWatch now;
    now.valid = true;
    now.identity = kind == ETERNALSONATA_BATTLE_ACTOR_PARTY ? unit.character : unit.name_id;
    now.status_mask = ReadStatusMask(kind, slot);
    now.alive = unit.alive;
    ReadUnitStats(kind, slot, now.stats);

    const UnitWatch before = watch[slot];
    watch[slot] = now;
    if (before.valid && before.identity == now.identity) {
      PublishUnitChanges(kind, slot, before, now, unit);
    }
  }
}

// Runs once per battle frame, off the back of the battle FSM. Sampling from
// the FSM rather than from the host's frame callback keeps this on the guest
// thread that owns the fields, and gives it a natural off switch: the FSM only
// runs while there is a battle.
void PollBattleUnits() {
  if (!Available() || !g_runtime) {
    for (auto& watch : g_party_watch) {
      watch.valid = false;
    }
    for (auto& watch : g_enemy_watch) {
      watch.valid = false;
    }
    ForgetUnitPositions();
    return;
  }
  // Positions are published straight to callers, so they are sampled whether
  // or not anything is listening for events.
  PollUnitPositions();
  if (!g_runtime->mod_registry()) {
    for (auto& watch : g_party_watch) {
      watch.valid = false;
    }
    for (auto& watch : g_enemy_watch) {
      watch.valid = false;
    }
    return;
  }
  PollSide(ETERNALSONATA_BATTLE_ACTOR_PARTY, g_party_watch, ETERNALSONATA_BATTLE_MAX_PARTY);
  PollSide(ETERNALSONATA_BATTLE_ACTOR_ENEMY, g_enemy_watch, ETERNALSONATA_BATTLE_MAX_ENEMIES);
}

uint32_t AbilityIdFromRecord(uint32_t record) {
  if (!record) {
    return 0;
  }
  const Actor actor = CurrentActor();
  uint32_t table = 0;
  if (actor.kind == ETERNALSONATA_BATTLE_ACTOR_PARTY && actor.slot >= 0 &&
      actor.slot < PartyCount()) {
    table = battle::PartyRecord(static_cast<uint32_t>(actor.slot)) +
            kPartyAbilityTableOffset;
  } else if (actor.kind == ETERNALSONATA_BATTLE_ACTOR_ENEMY) {
    table = kEnemyAbilityTableAddr;
  }
  for (uint32_t id = 1; table && id <= kAbilityIdMax; ++id) {
    if (ReadGuest<uint32_t>(table + id * 4u) == record) {
      return id;
    }
  }
  return 0;
}

}  // namespace

void BindBattleSystem(rex::Runtime* runtime) { g_runtime = runtime; }

// See EternalSonataHoldWrapUpScreens. Steady clock milliseconds.
std::atomic<int64_t> g_wrap_up_hold_until{0};

int64_t SteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool WrapUpInputHeld(uint32_t fsm_state) {
  return (fsm_state == battle::kFsmStateEndOfBattle || fsm_state == battle::kFsmStateLevelUp) &&
         SteadyMs() < g_wrap_up_hold_until.load(std::memory_order_relaxed);
}

void NotifyBattleAbility(uint32_t ability, uint32_t action) {
  const uint16_t kind = ability > 0 && ability <= 512
                            ? ReadGuest<uint16_t>(kMagicTableAddr + (ability - 1u) *
                                                                     kMagicStride +
                                                 kMagicKindOffset)
                            : 0;
  PublishBattleAction(kind == 1 ? ETERNALSONATA_BATTLE_EVENT_ATTACK
                                : ETERNALSONATA_BATTLE_EVENT_ABILITY,
                      ability, action, ability);
}

void NotifyBattleItem(uint32_t item) {
  PublishBattleAction(ETERNALSONATA_BATTLE_EVENT_ITEM, item, 0, 0);
}

}  // namespace eternalsonata

REX_EXTERN(__imp__sub_8219CE70);
REX_HOOK_RAW(sub_8219CE70) {
  const u32 action = REX_LOAD_U32(ctx.r3.u32);
  const u32 ability_record = ctx.r4.u32;
  const u32 ability = eternalsonata::AbilityIdFromRecord(ability_record);
  __imp__sub_8219CE70(ctx, base);
  if (ability) {
    eternalsonata::NotifyBattleAbility(ability, action);
  }
}

REX_EXTERN(__imp__sub_821E6BA8);
REX_HOOK_RAW(sub_821E6BA8) {
  const u32 item = ctx.r3.u32;
  __imp__sub_821E6BA8(ctx, base);
  eternalsonata::NotifyBattleItem(item);
}

REX_EXTERN(__imp__sub_821AF7D0);
REX_HOOK_RAW(sub_821AF7D0) {
  __imp__sub_821AF7D0(ctx, base);
  eternalsonata::g_last_critical = ctx.r3.u32 != 0;
}

REX_EXTERN(__imp__sub_821B0A58);
REX_HOOK_RAW(sub_821B0A58) {
  const int target_kind = static_cast<int>(ctx.r4.u32);
  const int target_slot = static_cast<int>(ctx.r5.u32);
  const int amount = static_cast<int32_t>(ctx.r6.u32);
  __imp__sub_821B0A58(ctx, base);
  eternalsonata::PublishBattleEffect(target_kind, target_slot, amount);
}

// Whether a button mask is pressed on any pad; the results and level-up screens
// advance through it. Answers no while a picture of them is being taken.
REX_EXTERN(__imp__sub_82199408);
REX_HOOK_RAW(sub_82199408) {
  if (eternalsonata::WrapUpInputHeld(REX_LOAD_U32(eternalsonata::battle::kManager +
                                                  eternalsonata::battle::kFsmStateOffset))) {
    ctx.r3.u64 = 0;
    return;
  }
  __imp__sub_82199408(ctx, base);
}

// The battle state machine (battle_layout.h "Battle FSM"), which runs once per
// frame for as long as a battle is live. Sampling after it means the frame's
// status expiries, buffs and deaths have all already landed.
REX_EXTERN(__imp__sub_821ACBF8);
REX_HOOK_RAW(sub_821ACBF8) {
  __imp__sub_821ACBF8(ctx, base);
  eternalsonata::PollBattleUnits();
}

// Party controller pad read (docs/enemies.md "Reading the press"). With auto_parry
// on, the button the player would press is added to the pressed mask of every
// live pad for this call, so the cue window, input latch and mark all run as for
// a real press. A counters when the counter window holds, otherwise B guards.
// The read drops A on flag bit 2 or the turn lock, and B on flag bit 0x10, so
// those pick the button here too.
// While an enemy acts and it is not this member's turn, the player's own A and
// B are hidden from the read: an early or late press would lock the member out.
REX_EXTERN(__imp__sub_821C6E68);
REX_EXTERN(__imp__sub_821C5038);
REX_EXTERN(__imp__sub_821C4F38);
REX_EXTERN(__imp__sub_821B09F0);
REX_HOOK_RAW(sub_821C6E68) {
  constexpr u32 kManager = 0x824D0440u;
  constexpr u32 kCueState = 0x82552714u;
  constexpr u32 kTurn = 0x825526C0u;
  constexpr u32 kPadActive = 0x824BB41Au;
  constexpr u32 kPadPressed = 0x824BB5C4u;
  constexpr u32 kPadStride = 464u;
  constexpr u32 kPadCount = 5u;
  constexpr u32 kInputOffset = 81848u;

  const u32 self = ctx.r3.u32;
  const u32 record = REX_LOAD_U32(self + 32u);
  bool defending = false;
  if (REXCVAR_GET(auto_parry) && record && !REX_LOAD_U8(self + 8u)) {
    // Acting unit {kind, slot} as sub_821980D0 reads it; kind 0 is the party.
    const u32 turn = REX_LOAD_U32(kTurn);
    const u32 actor = turn ? REX_LOAD_U32(turn + 196u) : 0u;
    defending = actor && REX_LOAD_U32(actor) != 0;
  }
  if (!defending) {
    __imp__sub_821C6E68(ctx, base);
    return;
  }

  const u32 map = REX_LOAD_U32(kManager + 533144u);
  const u32 mask_a = REX_LOAD_U32(map);
  const u32 mask_b = REX_LOAD_U32(map + 4u);
  u32 press_mask = 0;
  if (REX_LOAD_U32(kCueState) == 2u && REX_LOAD_U8(record + kInputOffset) == 0) {
    ctx.r3.u64 = self;
    __imp__sub_821C4F38(ctx, base);
    const bool guard_open = (ctx.r3.u32 & 0xFFu) != 0;
    ctx.r3.u64 = self;
    __imp__sub_821C5038(ctx, base);
    const bool counter_open = (ctx.r3.u32 & 0xFFu) != 0;
    ctx.r3.u64 = kManager;
    __imp__sub_821B09F0(ctx, base);
    const bool locked = (ctx.r3.u32 & 0xFFu) != 0;
    ctx.r3.u64 = self;

    const u32 flags = REX_LOAD_U8(self + 60u);
    const bool can_a = !locked && !(flags & 0x2u);
    const bool can_b = !(flags & 0x10u);
    if (counter_open && can_a) {
      press_mask = mask_a;
    } else if (guard_open && can_b) {
      press_mask = mask_b;
    }
  }

  u32 saved[kPadCount] = {};
  for (u32 pad = 0; pad < kPadCount; ++pad) {
    if (REX_LOAD_U8(kPadActive + kPadStride * pad)) {
      const u32 addr = kPadPressed + kPadStride * pad;
      saved[pad] = REX_LOAD_U32(addr);
      REX_STORE_U32(addr, (saved[pad] & ~(mask_a | mask_b)) | press_mask);
    }
  }
  __imp__sub_821C6E68(ctx, base);
  for (u32 pad = 0; pad < kPadCount; ++pad) {
    if (REX_LOAD_U8(kPadActive + kPadStride * pad)) {
      REX_STORE_U32(kPadPressed + kPadStride * pad, saved[pad]);
    }
  }
}

// Hit resolution at a contact point (r8). A NaN point spreads into the popups
// and the battle camera and hangs both, so it falls back to the target's
// position here.
REX_EXTERN(__imp__sub_821B4508);
REX_HOOK_RAW(sub_821B4508) {
  using namespace eternalsonata;
  const u32 point = ctx.r8.u32;
  const u32 target = ctx.r5.u32;
  bool finite = true;
  for (u32 i = 0; i < 3; ++i) {
    finite &= std::isfinite(std::bit_cast<float>(REX_LOAD_U32(point + 4 * i)));
  }
  if (!finite) {
    const int kind = static_cast<int>(REX_LOAD_U32(target));
    const int slot = static_cast<int>(REX_LOAD_U8(target + 4));
    const uint32_t node = SceneNode(kind, slot);
    const uint32_t scratch = PositionScratch();
    float pos[3] = {0.0f, 0.0f, 0.0f};
    if (node && scratch) {
      g_get_scene_position(scratch, kSceneManager, node);
      for (u32 i = 0; i < 3; ++i) {
        pos[i] = std::bit_cast<float>(REX_LOAD_U32(scratch + 4 * i));
      }
    }
    pos[1] += 1.0f;
    for (u32 i = 0; i < 3; ++i) {
      REX_STORE_U32(point + 4 * i, std::bit_cast<u32>(pos[i]));
    }
    REXLOG_WARN("[battle] NaN hit point on {}:{} replaced with ({}, {}, {})", kind, slot, pos[0],
                pos[1], pos[2]);
  }
  __imp__sub_821B4508(ctx, base);
}

// Damage popup placement, rewritten with an iteration cap. The guest version
// steps the new popup up (and sideways at the top of the screen) until no live
// popup is within 28 x 32 px, with no bound: a NaN projection or a camera that
// keeps the sideways steps on top of the other popup froze a battle forever.
// On the cap the popup keeps its start position and the inputs are logged.
REX_EXTERN(sub_82108660);
REX_EXTERN(sub_821BDAE8);
REX_HOOK_RAW(sub_821BDC10) {
  constexpr u32 kCamera = 0x82440618u;
  constexpr u32 kSlots = 16u;
  constexpr u32 kSlotStride = 56u;
  constexpr int kMaxSteps = 512;

  const u32 popups = ctx.r3.u32;
  const u32 pos = ctx.r4.u32;
  auto load_f = [&](u32 a) { return std::bit_cast<float>(REX_LOAD_U32(a)); };
  auto store_f = [&](u32 a, float v) { REX_STORE_U32(a, std::bit_cast<u32>(v)); };

  PPCContext call = ctx;
  call.r1.u32 = ctx.r1.u32 - 0x100u;
  REX_STORE_U32(call.r1.u32, ctx.r1.u32);
  const u32 point = call.r1.u32 + 0x50u;
  const u32 other = call.r1.u32 + 0x60u;
  const u32 screen_a = call.r1.u32 + 0x70u;
  const u32 screen_b = call.r1.u32 + 0x80u;

  const u32 camera = REX_LOAD_U32(kCamera);
  auto project = [&](u32 out, u32 in) {
    call.r3.u64 = out;
    call.r4.u64 = camera;
    call.r5.u64 = in;
    sub_82108660(call, base);
  };

  const float start[3] = {load_f(pos), load_f(pos + 4), load_f(pos + 8)};
  float x = start[0];
  float y = start[1];
  store_f(point + 8, start[2]);
  int steps = 0;
  for (; steps < kMaxSteps; ++steps) {
    store_f(point, x);
    store_f(point + 4, y);
    bool overlap = false;
    for (u32 k = 0; k < kSlots && !overlap; ++k) {
      const u32 slot = popups + 20u + kSlotStride * k;
      const bool fresh = REX_LOAD_U32(slot + 24) != 0 &&
                         static_cast<int32_t>(REX_LOAD_U32(slot + 28)) <= 60;
      if (!REX_LOAD_U8(slot) || fresh || !camera) {
        continue;
      }
      for (u32 i = 0; i < 3; ++i) {
        REX_STORE_U32(other + 4 * i, REX_LOAD_U32(slot + 4 + 4 * i));
      }
      project(screen_a, point);
      project(screen_b, other);
      // NaN must count as overlapping, as the guest's "> 28" tests do.
      overlap = !(std::fabs(load_f(screen_a + 4) - load_f(screen_b + 4)) > 28.0f) &&
                !(std::fabs(load_f(screen_a) - load_f(screen_b)) > 32.0f);
    }
    if (!overlap) {
      break;
    }
    call.r3.u64 = popups;
    call.r4.u64 = point;
    sub_821BDAE8(call, base);
    y = static_cast<float>(call.f1.f64) + y;
    store_f(point + 4, y);
    if (camera) {
      project(screen_a, point);
      if (load_f(screen_a + 4) < 128.0f) {
        y = start[1];
        x = x + 0.69999999f;
      }
    }
  }

  if (steps == kMaxSteps) {
    REXLOG_WARN("[battle] popup placement gave up: start ({}, {}, {}) last ({}, {}) camera {:08X}",
                start[0], start[1], start[2], x, y, camera);
    for (u32 k = 0; k < kSlots; ++k) {
      const u32 slot = popups + 20u + kSlotStride * k;
      if (REX_LOAD_U8(slot)) {
        REXLOG_WARN("[battle]   popup {} at ({}, {}, {}) task {:08X} age {}", k,
                    load_f(slot + 4), load_f(slot + 8), load_f(slot + 12),
                    REX_LOAD_U32(slot + 24), static_cast<int32_t>(REX_LOAD_U32(slot + 28)));
      }
    }
    x = start[0];
    y = start[1];
  }
  store_f(pos, x);
  store_f(pos + 4, y);
}

// ---------------------------------------------------------------------------
// Public C ABI (see src/eternalsonata_battle_api.h)
// ---------------------------------------------------------------------------

using namespace eternalsonata;

extern "C" REX_MOD_PLUGIN_EXPORT uint32_t EternalSonataBattleAbiVersion(void) {
  return ETERNALSONATA_BATTLE_ABI_VERSION;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetBattleState(
    EternalSonataBattleState* out) {
  if (!out) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_ARGUMENT;
  }
  std::memset(out, 0, sizeof(*out));
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }

  out->active = 1;
  out->fsm_state =
      static_cast<int32_t>(ReadGuest<uint32_t>(battle::kManager + battle::kFsmStateOffset));
  out->party_count = PartyCount();
  out->enemy_count = EnemyCount();

  const Actor actor = CurrentActor();
  out->actor_kind = actor.kind;
  out->actor_slot = actor.slot;
  out->can_win_now = CanWinNow() ? 1 : 0;
  FillTimers(out);
  FillWrapUp(out);
  return ETERNALSONATA_BATTLE_OK;
}

extern "C" REX_MOD_PLUGIN_EXPORT void EternalSonataHoldWrapUpScreens(int milliseconds) {
  eternalsonata::g_wrap_up_hold_until.store(milliseconds > 0 ? eternalsonata::SteadyMs() + milliseconds : 0,
                                            std::memory_order_relaxed);
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetBattlePartyCount(void) {
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  return PartyCount();
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetBattleEnemyCount(void) {
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  return EnemyCount();
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetBattlePartyUnit(
    int slot, EternalSonataBattleUnit* out) {
  if (!out) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_ARGUMENT;
  }
  std::memset(out, 0, sizeof(*out));
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  return FillUnit(ETERNALSONATA_BATTLE_ACTOR_PARTY, slot, out)
             ? ETERNALSONATA_BATTLE_OK
             : ETERNALSONATA_BATTLE_ERR_INVALID_SLOT;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetBattleEnemy(
    int slot, EternalSonataBattleUnit* out) {
  if (!out) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_ARGUMENT;
  }
  std::memset(out, 0, sizeof(*out));
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  return FillUnit(ETERNALSONATA_BATTLE_ACTOR_ENEMY, slot, out)
             ? ETERNALSONATA_BATTLE_OK
             : ETERNALSONATA_BATTLE_ERR_INVALID_SLOT;
}

extern "C" REX_MOD_PLUGIN_EXPORT const char* EternalSonataGetBattleStateName(int state) {
  // Which states mean what is reverse-engineering, not UI, so it lives here
  // rather than in each mod that wants to show it: a mod that hardcoded this
  // table would silently go stale the moment another state is identified.
  // Every state 1..23 is now identified, so nothing in range returns "", but
  // the fallback stays for anything out of range.
  switch (static_cast<uint32_t>(state)) {
    case battle::kFsmStateReset:
      return "resetting";
    case battle::kFsmStateWaitScene:
      return "waiting for scene";
    case battle::kFsmStateSetup:
      return "setting up";
    case battle::kFsmStateIntroSetup:
      return "intro setup";
    case battle::kFsmStateIntro:
      return "intro";
    case battle::kFsmStateTurnStart:
      return "turn start";
    case battle::kFsmStateTurnSetup:
      return "turn setup";
    case battle::kFsmStateActorCamera:
      return "actor camera";
    case battle::kFsmStateActorCameraWait:
      return "actor camera wait";
    case battle::kFsmStateTurnOpen:
      return "opening turn";
    case battle::kFsmStateCommandWait:
      return "choosing command";
    case battle::kFsmStateTurn:
      return "playing";
    case battle::kFsmStateTurnEnd:
      return "end of turn";
    case battle::kFsmStateOutcome:
      return "deciding outcome";
    case battle::kFsmStateDefeat:
      return "defeat";
    case battle::kFsmStateEscaped:
      return "escaped";
    case battle::kFsmStateVictoryPose:
      return "victory pose";
    case battle::kFsmStateEndOfBattle:
      return "end of battle";
    case battle::kFsmStateLevelUp:
      return "level up";
    case battle::kFsmStatePartyLevelCheck:
      return "party level check";
    case battle::kFsmStatePartyLevelUp:
      return "party level up";
    case battle::kFsmStateWriteBack:
      return "writing stats back";
    case battle::kFsmStateTeardown:
      return "teardown";
    default:
      return "";
  }
}

extern "C" REX_MOD_PLUGIN_EXPORT const char* EternalSonataGetBattleEnemyName(int slot) {
  if (!Available()) {
    return "";
  }
  EternalSonataBattleUnit unit{};
  if (!FillUnit(ETERNALSONATA_BATTLE_ACTOR_ENEMY, slot, &unit)) {
    return "";
  }
  return EnemyNameFor(static_cast<uint32_t>(unit.name_id));
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataCanWinBattleNow(void) {
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  return CanWinNow() ? 1 : 0;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataWinBattle(void) {
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  PostToGuestMainThread([] { WinBattleOnGuestThread(0); });
  return ETERNALSONATA_BATTLE_QUEUED;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSkipBattleIntro(void) {
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  if (FsmState() != battle::kFsmStateIntro) {
    return ETERNALSONATA_BATTLE_ERR_NOT_IN_INTRO;
  }
  PostToGuestMainThread([] { SkipIntroOnGuestThread(); });
  return ETERNALSONATA_BATTLE_QUEUED;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetBattlePartyHp(int slot, int32_t hp) {
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  return SetPartyHp(slot, hp) ? ETERNALSONATA_BATTLE_OK : ETERNALSONATA_BATTLE_ERR_INVALID_SLOT;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetBattleEnemyHp(int slot, int32_t hp) {
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  return SetEnemyHp(slot, hp) ? ETERNALSONATA_BATTLE_OK : ETERNALSONATA_BATTLE_ERR_INVALID_SLOT;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetBattleUnitPosition(
    int side, int slot, EternalSonataBattlePosition* out) {
  if (!out) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_ARGUMENT;
  }
  std::memset(out, 0, sizeof(*out));
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  const int capacity = side == ETERNALSONATA_BATTLE_ACTOR_PARTY
                           ? ETERNALSONATA_BATTLE_MAX_PARTY
                           : ETERNALSONATA_BATTLE_MAX_ENEMIES;
  if ((side != ETERNALSONATA_BATTLE_ACTOR_PARTY &&
       side != ETERNALSONATA_BATTLE_ACTOR_ENEMY) ||
      slot < 0 || slot >= capacity) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_SLOT;
  }
  std::lock_guard<std::mutex> lock(g_position_mutex);
  const UnitTransform& entry = side == ETERNALSONATA_BATTLE_ACTOR_PARTY
                                   ? g_party_positions[slot]
                                   : g_enemy_positions[slot];
  if (!entry.valid) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_SLOT;
  }
  *out = entry.position;
  return ETERNALSONATA_BATTLE_OK;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataGetBattleUnitFacing(
    int side, int slot, EternalSonataBattleFacing* out) {
  if (!out) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_ARGUMENT;
  }
  std::memset(out, 0, sizeof(*out));
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  const int capacity = side == ETERNALSONATA_BATTLE_ACTOR_PARTY
                           ? ETERNALSONATA_BATTLE_MAX_PARTY
                           : ETERNALSONATA_BATTLE_MAX_ENEMIES;
  if ((side != ETERNALSONATA_BATTLE_ACTOR_PARTY &&
       side != ETERNALSONATA_BATTLE_ACTOR_ENEMY) ||
      slot < 0 || slot >= capacity) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_SLOT;
  }
  std::lock_guard<std::mutex> lock(g_position_mutex);
  const UnitTransform& entry = side == ETERNALSONATA_BATTLE_ACTOR_PARTY
                                   ? g_party_positions[slot]
                                   : g_enemy_positions[slot];
  if (!entry.valid) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_SLOT;
  }
  out->rotation = entry.rotation;
  out->forward = entry.forward;
  out->yaw = std::atan2(entry.forward.x, entry.forward.z);
  return ETERNALSONATA_BATTLE_OK;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetBattleUnitPosition(
    int side, int slot, const EternalSonataBattlePosition* position) {
  if (!position || !std::isfinite(position->x) || !std::isfinite(position->y) ||
      !std::isfinite(position->z)) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_ARGUMENT;
  }
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  if ((side != ETERNALSONATA_BATTLE_ACTOR_PARTY &&
       side != ETERNALSONATA_BATTLE_ACTOR_ENEMY) ||
      !SceneNode(side, slot)) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_SLOT;
  }
  const EternalSonataBattlePosition target = *position;
  PostToGuestMainThread([side, slot, target] {
    SetUnitTransformOnGuestThread(side, slot, target, false);
  });
  return ETERNALSONATA_BATTLE_QUEUED;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSetBattleUnitFacing(
    int side, int slot, const EternalSonataBattlePosition* rotation) {
  if (!rotation || !std::isfinite(rotation->x) || !std::isfinite(rotation->y) ||
      !std::isfinite(rotation->z)) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_ARGUMENT;
  }
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  if ((side != ETERNALSONATA_BATTLE_ACTOR_PARTY &&
       side != ETERNALSONATA_BATTLE_ACTOR_ENEMY) ||
      !SceneNode(side, slot)) {
    return ETERNALSONATA_BATTLE_ERR_INVALID_SLOT;
  }
  const EternalSonataBattlePosition target = *rotation;
  PostToGuestMainThread([side, slot, target] {
    SetUnitTransformOnGuestThread(side, slot, target, true);
  });
  return ETERNALSONATA_BATTLE_QUEUED;
}

extern "C" REX_MOD_PLUGIN_EXPORT int EternalSonataSkipBattleTurn(void) {
  if (!Available()) {
    return ETERNALSONATA_BATTLE_ERR_UNAVAILABLE;
  }
  if (!CanSkipTurn()) {
    return ETERNALSONATA_BATTLE_ERR_NOT_IN_TURN;
  }
  // Advance the FSM from state 12 (playing) directly to state 13 (end of
  // turn). State 13 holds until sub_821AA730 agrees the action has finished
  // resolving, then runs the end-of-turn passes and goes back to state 7
  // (turn start) for the next actor. This is safe even if an action is
  // mid-resolution: state 13 waits it out on its own.
  WriteGuest32(battle::kManager + battle::kFsmStateOffset, battle::kFsmStateTurnEnd);
  return ETERNALSONATA_BATTLE_OK;
}
