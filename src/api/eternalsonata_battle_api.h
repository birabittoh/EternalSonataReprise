// eternalsonata - ReXGlue Recompiled Project
//
// Public C ABI for reading the state of an in-progress battle, and for the one
// battle action the host knows how to perform safely: forcing a win.
//
// This exists so a mod never has to know a single guest address. The battle
// manager's layout, the per-unit FSM and the asymmetry in the game's own
// battle-over predicate all live in the host now (src/battle_layout.h and
// src/battle_system.cpp); a mod asks questions instead of chasing pointers.
//
// This is a separate ABI from eternalsonata_party_api.h on purpose. The party
// API describes who is recruited and what their stats are, which is save state
// and outlives any battle; this one describes a battle that exists for a few
// seconds and is gone. They version independently.
//
// A mod does NOT link against this project. Copy this header into the mod and
// resolve the entry points at runtime out of the host executable, the same way
// the party API is used (see eternalsonata_party_api.h):
//
//     auto win = reinterpret_cast<EternalSonataWinBattleFn>(
//         GetProcAddress(GetModuleHandle(nullptr), "EternalSonataWinBattle"));
//     if (win) { win(); }
//
// Always null-check: a mod built against a newer host must still load on an
// older one. Check EternalSonataBattleAbiVersion() before using anything added
// after version 1.
//
// Threading. Every entry point here is safe to call from any thread, including
// the ImGui draw thread. The readers answer from guest memory immediately, so
// a UI can call them every frame. EternalSonataWinBattle queues its work onto
// the guest main thread and returns ETERNALSONATA_BATTLE_QUEUED; see its own
// comment for why it may then sit queued for several frames.

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Bumped whenever anything below changes meaning. Additive changes bump the
// version; existing entry points keep their signature.
#define ETERNALSONATA_BATTLE_ABI_VERSION 2u

// Battle action events on the shared mod registry bus. Each carries an
// EternalSonataBattleAction in payload.bytes. payload.u64 is action_id and
// payload.f64 is distance, for listeners that only need the common value.
// The byte span is valid only during the callback, so retain a copy if needed.
#define ETERNALSONATA_BATTLE_EVENT_ATTACK "eternalsonata.battle.attack"
#define ETERNALSONATA_BATTLE_EVENT_ABILITY "eternalsonata.battle.ability"
#define ETERNALSONATA_BATTLE_EVENT_ITEM "eternalsonata.battle.item"
#define ETERNALSONATA_BATTLE_EVENT_DAMAGE "eternalsonata.battle.damage"
#define ETERNALSONATA_BATTLE_EVENT_HEAL "eternalsonata.battle.heal"
#define ETERNALSONATA_BATTLE_EVENT_CRITICAL "eternalsonata.battle.critical"
#define ETERNALSONATA_BATTLE_EVENT_PARRY "eternalsonata.battle.parry"
#define ETERNALSONATA_BATTLE_EVENT_HARMONY_CHAIN "eternalsonata.battle.harmony_chain"
#define ETERNALSONATA_BATTLE_EVENT_COUNTERATTACK "eternalsonata.battle.counterattack"

// Per-unit condition events, one per unit per change. Unlike the action events
// above these are observed rather than intercepted: the host samples every live
// unit once per battle frame and reports what moved, so a change the game makes
// for any reason at all is reported, including the end-of-turn expiry passes
// and anything a mod does itself.
//
// STATUS_GAINED / STATUS_LOST carry an EternalSonataBattleStatus, with
// payload.u64 the status id. STAT_CHANGED carries an
// EternalSonataBattleStatChange, with payload.u64 the stat id and payload.f64
// the delta. DOWN / REVIVED carry an EternalSonataBattleDown, with payload.u64
// the slot and payload.f64 the current HP.
#define ETERNALSONATA_BATTLE_EVENT_STATUS_GAINED "eternalsonata.battle.status_gained"
#define ETERNALSONATA_BATTLE_EVENT_STATUS_LOST "eternalsonata.battle.status_lost"
#define ETERNALSONATA_BATTLE_EVENT_STAT_CHANGED "eternalsonata.battle.stat_changed"
#define ETERNALSONATA_BATTLE_EVENT_DOWN "eternalsonata.battle.down"
#define ETERNALSONATA_BATTLE_EVENT_REVIVED "eternalsonata.battle.revived"

// Results. Everything >= 0 is success.
enum {
  ETERNALSONATA_BATTLE_OK = 0,
  // The action was accepted and will be applied on a later guest frame. See
  // EternalSonataWinBattleFn.
  ETERNALSONATA_BATTLE_QUEUED = 1,

  // No battle is in progress, or the host is not bound yet (title screen,
  // loading). Every reader below reports this rather than inventing zeroes.
  ETERNALSONATA_BATTLE_ERR_UNAVAILABLE = -1,
  // The slot is past the live unit count for its side.
  ETERNALSONATA_BATTLE_ERR_INVALID_SLOT = -2,
  // The battle is not in its intro, so there is nothing to skip. Check
  // fsm_state against ETERNALSONATA_BATTLE_FSM_INTRO before offering the UI.
  ETERNALSONATA_BATTLE_ERR_NOT_IN_INTRO = -3,
  // The battle is not in a state where the current turn can be skipped: the
  // FSM is not in state 12, or nobody is acting.
  ETERNALSONATA_BATTLE_ERR_NOT_IN_TURN = -4,
  ETERNALSONATA_BATTLE_ERR_INVALID_ARGUMENT = -10
};

// Which side holds the turn. The game substitutes NONE when nothing is acting.
enum {
  ETERNALSONATA_BATTLE_ACTOR_PARTY = 0,
  ETERNALSONATA_BATTLE_ACTOR_ENEMY = 1,
  ETERNALSONATA_BATTLE_ACTOR_NONE = 2
};

// The game fields at most three party members in a battle. There is no
// equivalent hard cap on the enemy side; this is a sanity bound for callers
// that want a fixed array, and the live count is always the real answer.
#define ETERNALSONATA_BATTLE_MAX_PARTY 3
#define ETERNALSONATA_BATTLE_MAX_ENEMIES 16

// The per-unit FSM value the game returns for "no such unit".
#define ETERNALSONATA_BATTLE_UNIT_STATE_NONE 101

enum {
  ETERNALSONATA_BATTLE_LIGHT_UNKNOWN = 0,
  ETERNALSONATA_BATTLE_LIGHT = 1,
  ETERNALSONATA_BATTLE_DARK = 2
};

enum {
  ETERNALSONATA_BATTLE_RANGE_UNKNOWN = 0,
  ETERNALSONATA_BATTLE_RANGE_NEAR = 1,
  ETERNALSONATA_BATTLE_RANGE_FAR = 2
};

// Immutable action data copied into an event payload. action_id is the exact
// move record selected by the game for ATTACK and ABILITY, so attacks selected
// from different ranges remain distinct. It is an item id for ITEM. distance
// is negative when the action does not expose a target distance.
typedef struct EternalSonataBattleAction {
  int32_t actor_kind;
  int32_t actor_slot;
  int32_t character;
  int32_t action_id;
  int32_t light_state;
  int32_t range;
  float distance;
  int32_t ability_strength;
  int32_t harmony_chain;
  int32_t counterattack;
  int32_t reserved[2];
} EternalSonataBattleAction;

enum {
  ETERNALSONATA_BATTLE_EFFECT_CRITICAL = 1 << 0,
  ETERNALSONATA_BATTLE_EFFECT_PARRIED = 1 << 1,
  ETERNALSONATA_BATTLE_EFFECT_HARMONY_CHAIN = 1 << 2,
  ETERNALSONATA_BATTLE_EFFECT_COUNTERATTACK = 1 << 3,
  // The target guarded (PARRIED) or countered (PARRIED | COUNTERED) the hit.
  // A countered hit deals no damage; COUNTERATTACK marks the strike back.
  ETERNALSONATA_BATTLE_EFFECT_COUNTERED = 1 << 4
};

typedef struct EternalSonataBattleEffect {
  int32_t source_kind;
  int32_t source_slot;
  int32_t source_character;
  int32_t target_kind;
  int32_t target_slot;
  int32_t target_character;
  int32_t action_id;
  int32_t amount;
  int32_t flags;
  int32_t ability_strength;
  int32_t reserved[6];
} EternalSonataBattleEffect;

// Status ailments are one bit each in a per-unit mask, ids 0 through 9. The
// game addresses them by this id everywhere: sub_8218CEF8 sets the bit,
// sub_8218D140 clears it, sub_82190798 tests it, and the ability and item
// effect records name one as `id + 1`.
//
// The ids are deliberately NOT given names here. Which id is poison and which
// is darkness has not been established from the executable, and a mod carrying
// a guessed table would be wrong in a way nothing would catch. What IS known,
// from the game's own code, is behavioural:
//
//   0..3  mutually exclusive. Applying any one of them clears whichever of the
//         four was already up (sub_8218CD88 picks it), and the four share one
//         expiry counter, so they are the "incapacitated" family.
//   4, 5  share an expiry counter with each other.
//   6..9  one expiry counter each.
//      9  halves the afflicted party member's action rate while it is up, and
//         restores it on removal (sub_8218D408 / sub_8218D140 pass 0.5 and 1.0
//         to sub_821A4EB0).
//
// Every one of the ten expires by itself after four of the afflicted unit's
// turns, unless equipment grants immunity (sub_821A4830).
#define ETERNALSONATA_BATTLE_STATUS_COUNT 10

// The three stats an ability is allowed to buff or debuff mid-battle, and the
// only three the host watches. The game clamps each to within 30% of the
// unit's pristine value, so a reported change is always inside that band.
enum {
  ETERNALSONATA_BATTLE_STAT_ATTACK = 0,
  ETERNALSONATA_BATTLE_STAT_DEFENSE = 1,
  ETERNALSONATA_BATTLE_STAT_SPEED = 2
};

// source_* on all three structs below is whichever unit held the turn when the
// change was seen, as a best-effort attribution: the host samples state rather
// than intercepting the ability, so a change that lands outside anyone's turn
// (an end-of-turn expiry, say) reports ETERNALSONATA_BATTLE_ACTOR_NONE and a
// slot of -1 rather than blaming the previous actor.
typedef struct EternalSonataBattleStatus {
  int32_t target_kind;
  int32_t target_slot;
  int32_t target_character;
  int32_t status;  // 0 .. ETERNALSONATA_BATTLE_STATUS_COUNT - 1
  // The unit's whole status mask as it stands after the change, so a listener
  // can see the rest of what is on the unit without a second call.
  int32_t status_mask;
  int32_t gained;  // 1 on STATUS_GAINED, 0 on STATUS_LOST
  int32_t source_kind;
  int32_t source_slot;
  int32_t source_character;
  int32_t reserved[3];
} EternalSonataBattleStatus;

typedef struct EternalSonataBattleStatChange {
  int32_t target_kind;
  int32_t target_slot;
  int32_t target_character;
  int32_t stat;  // ETERNALSONATA_BATTLE_STAT_*
  int32_t previous;
  int32_t current;
  int32_t delta;  // current - previous; negative for a debuff
  int32_t source_kind;
  int32_t source_slot;
  int32_t source_character;
  int32_t reserved[2];
} EternalSonataBattleStatChange;

// DOWN fires when a unit stops counting as standing, which for a party member
// is the game's own KO and for an enemy is its death. REVIVED fires on the way
// back. Both use the same liveness test EternalSonataBattleUnit::alive reports,
// so the two never disagree.
typedef struct EternalSonataBattleDown {
  int32_t target_kind;
  int32_t target_slot;
  int32_t target_character;
  int32_t hp;
  int32_t hp_max;
  int32_t status_mask;
  int32_t source_kind;
  int32_t source_slot;
  int32_t source_character;
  int32_t reserved[3];
} EternalSonataBattleDown;

// The battle state machine's states run 1..23. The ones worth naming:
//
// INTRO is the opening flourish, the camera circling while both sides say
// their lines. TURN is the battle actually being played, and covers the whole
// of every turn, the player's and the enemies' alike, so it is where a battle
// spends nearly all of its time; TURN_END follows it for the hand-off between
// turns. ENDING is the start of the wrap-up: end of battle, the level-up
// screens, a conditional party-level-up screen, the write-back of battle HP
// into the save, then teardown at TEARDOWN.
//
// Compare fsm_state >= ENDING rather than against any single wrap-up state:
// two of them are skipped unless the encounter earns a party level, and the
// write-back lasts a frame or two. Nothing can be forced from there.
#define ETERNALSONATA_BATTLE_FSM_INTRO 5
#define ETERNALSONATA_BATTLE_FSM_COMMAND_WAIT 11
#define ETERNALSONATA_BATTLE_FSM_TURN 12
#define ETERNALSONATA_BATTLE_FSM_TURN_END 13
// Where the three endings are told apart: the game reaches OUTCOME once and
// leaves it, in the same frame, for exactly one of DEFEAT, ESCAPED or ENDING.
#define ETERNALSONATA_BATTLE_FSM_OUTCOME 14
// The battle was lost, or the party ran. Neither is part of the wrap-up chain
// below, so neither is covered by fsm_state >= ENDING; test for them
// separately. DEFEAT is terminal in the battle FSM itself: the game-over
// hand-off happens elsewhere and the state never advances again. ESCAPED waits
// out a short timer, or a button press, and then jumps straight to the HP
// write-back, skipping the results and rewards entirely.
#define ETERNALSONATA_BATTLE_FSM_DEFEAT 15
#define ETERNALSONATA_BATTLE_FSM_ESCAPED 16
#define ETERNALSONATA_BATTLE_FSM_ENDING 18
#define ETERNALSONATA_BATTLE_FSM_TEARDOWN 23

// A snapshot of the whole battle, as of the moment of the call.
typedef struct EternalSonataBattleState {
  int32_t active;  // 1 while a battle is in progress
  // Battle state machine state, 1..23. The one worth recognising is
  // ETERNALSONATA_BATTLE_FSM_TURN: it covers the whole of every turn, both
  // sides', and is where a battle spends nearly all of its time.
  int32_t fsm_state;
  int32_t party_count;  // live party units
  int32_t enemy_count;  // live enemy units
  int32_t actor_kind;   // ETERNALSONATA_BATTLE_ACTOR_*
  int32_t actor_slot;   // the acting unit's slot on its own side
  // 1 when a forced win would take effect on this frame. The game only checks
  // whether the enemies are dead while a party member holds the turn and no
  // action is mid-resolution, so this is 0 for most of an enemy's turn. A
  // queued EternalSonataWinBattle waits for this by itself; the flag is here
  // so a UI can say why nothing has happened yet.
  int32_t can_win_now;
  // The two per-turn timers. Both come from one per-actor object the
  // game refreshes each turn; see battle_layout.h "Turn timers" for the full
  // reverse-engineering writeup. Both report
  // command_timer_ticks == -1 / turn_end_ticks == -1 when the object is not
  // currently resolvable (e.g. between turns).
  //
  // command_timer_active: 1 while the command timer is armed and counting
  // down (armed the instant a command is committed, i.e. from FSM state 11
  // onward). command_timer_ticks: ticks left, in 1/300s units (divide by 300
  // for seconds). Its starting value depends on the current party level, and
  // at party level 1 the game ignores this timer for completion purposes
  // entirely (see battle_layout.h) - a UI may want to say so rather than
  // just showing a number that never seems to matter.
  int32_t command_timer_active;
  int32_t command_timer_ticks;
  // turn_end_mode: 2 or 3, selecting how turn_end_ticks decays (see
  // battle_layout.h); 0 if unavailable. turn_end_ticks: ticks left, 1/300s
  // units, before FSM state 12 lets the turn advance to state 13. Armed at
  // the same instant as the command timer, but only consulted once the FSM
  // reaches state 12.
  int32_t turn_end_mode;
  int32_t turn_end_ticks;
  // The wrap-up screens, for taking a picture at the right moment.
  // results_settled: 1 while state ENDING shows the counted results and waits
  // for the player. levelup_slot: the battle slot (0..2) whose level-up page is
  // complete, new magic included, and waiting for the player; -1 otherwise.
  // That slot's character already has the new level when this is set.
  int32_t results_settled;
  int32_t levelup_slot;
  int32_t reserved[3];  // zero-filled; room for later additions
} EternalSonataBattleState;

// One unit on either side. Fields the host cannot resolve for that side are
// left at the "unknown" values noted below rather than being faked.
typedef struct EternalSonataBattleUnit {
  int32_t slot;       // index within its own side
  int32_t character;  // party: character id 1..10 (see the party API). enemy: 0
  // Level and HP, for both sides. On the enemy side these live in whichever
  // of the record's two "part" sub-records is currently live (bosses that
  // change form are why there are two), so all three are left at -1 in the
  // rare case that index reads out of range.
  int32_t level;
  int32_t hp;
  int32_t hp_max;
  // Current/max HP as a 0.0 to 1.0 fraction, for both sides, or -1.0f if it
  // could not be determined. Use this for a health bar rather than dividing
  // hp by hp_max yourself: on the enemy side it is a value the game caches
  // and keeps in step with the pair (max * ratio == hp), and most of its own
  // liveness checks, including the battle-over predicate, read it rather than
  // the raw counter. On the party side the game has no cached copy and
  // computes the same quotient on demand, which is what is done here.
  float hp_ratio;
  int32_t alive;       // 1 while the game still counts this unit as standing
  int32_t acting;      // 1 if this unit currently holds the turn
  int32_t unit_state;  // per-unit FSM state, ETERNALSONATA_BATTLE_UNIT_STATE_NONE if absent
  int32_t resolving;   // 1 while this unit's action is mid-resolution
  int32_t flags;       // enemy: the record's flag bits (bit 9 = targetable). party: 0
  // Enemy: the id its display name is looked up by; 0 if unavailable. Pass
  // the slot to EternalSonataGetBattleEnemyName rather than using this
  // directly. Party: 0, since `character` already identifies those.
  int32_t name_id;
  // The unit's status ailments, one bit per status id; see
  // ETERNALSONATA_BATTLE_STATUS_COUNT. 0 when the unit is clean.
  int32_t status_mask;
  int32_t reserved[3];  // zero-filled; room for later additions
} EternalSonataBattleUnit;

// A point in the battle scene, in the same units and axes the overworld API's
// EternalSonataFieldPosition uses: the two sides share one scene graph, and a
// battle runs with the field still loaded underneath it.
typedef struct EternalSonataBattlePosition {
  float x;
  float y;
  float z;
} EternalSonataBattlePosition;

// Which way a unit is turned. Reported three ways because the game itself uses
// two of them and they are not interchangeable.
typedef struct EternalSonataBattleFacing {
  // The node's own euler rotation, in radians, as the overworld API's camera
  // rotation reports it. This is what the setter writes.
  EternalSonataBattlePosition rotation;
  // The unit's forward direction as a unit vector, taken from its world
  // matrix. This is the game's own answer: sub_82190438, the "is my attacker
  // inside my reaction cone" test, measures the angle between exactly this
  // vector and the direction to the other unit. Prefer it over `rotation`
  // whenever what you want is where the unit is looking, since a parent node
  // or an animation can turn a unit without its own euler triple changing.
  EternalSonataBattlePosition forward;
  // The forward vector as a single angle around the vertical axis, radians,
  // atan2(forward.x, forward.z): 0 faces +Z and the angle grows towards +X.
  float yaw;
} EternalSonataBattleFacing;

// ---------------------------------------------------------------------------
// Capability and state
// ---------------------------------------------------------------------------

// Host ABI version, so a mod can tell what it is talking to.
typedef uint32_t (*EternalSonataBattleAbiVersionFn)(void);

// True while a battle is in progress. This predates the rest of this header
// and is the same symbol mods were already using; battle state is not reliably
// derivable from guest memory alone, because the field stays loaded underneath
// a battle and the game's scene-mode register only exposes a battle's end.
typedef int (*EternalSonataIsBattleActiveFn)(void);

// Fills `out` with a snapshot of the current battle. Returns
// ETERNALSONATA_BATTLE_OK, or ETERNALSONATA_BATTLE_ERR_UNAVAILABLE with `out`
// zeroed when no battle is in progress.
typedef int (*EternalSonataGetBattleStateFn)(EternalSonataBattleState* out);

// A short human-readable name for a battle state machine state, e.g. "intro",
// "playing", "end of turn". Never null; "" for anything outside the machine's
// 1..23 range, so a caller can fall back to printing the number. All 23 states
// are named, but do not rely on any particular wording: the names describe
// reverse-engineered behaviour and get sharper as the understanding does.
//
// Prefer this to switching on fsm_state yourself. A mod carrying its own copy
// of the table goes stale, which is not hypothetical: states 5, 12, 13 and 15
// were identified after this API was first written, and the remaining eleven
// after that.
typedef const char* (*EternalSonataGetBattleStateNameFn)(int state);

// Live unit counts, or a negative error. Same figures as the snapshot's
// party_count / enemy_count, for callers that only want the one number.
typedef int (*EternalSonataGetBattlePartyCountFn)(void);
typedef int (*EternalSonataGetBattleEnemyCountFn)(void);

// Fills `out` with one unit's state. `slot` is 0-based within its own side and
// must be below that side's live count. Returns ETERNALSONATA_BATTLE_OK or a
// negative error, with `out` zeroed on failure.
typedef int (*EternalSonataGetBattlePartyUnitFn)(int slot, EternalSonataBattleUnit* out);
typedef int (*EternalSonataGetBattleEnemyFn)(int slot, EternalSonataBattleUnit* out);

// Display name of the enemy in `slot`, from the game's own text. Never null.
//
// Returns "" the first time a given enemy type is asked for, and its name from
// the next frame onward: resolving it means calling into the guest, which
// cannot happen on the thread a UI draws from, so the lookup is queued and
// cached. Calling this every frame is the intended use and is cheap after the
// first hit. The text is single-byte (CP1252/Latin-1), not UTF-8, the same as
// the party API's names.
//
// Party members have no equivalent here on purpose: use the party API's
// EternalSonataGetCharacterName with the unit's `character`, which also
// honours any renames a mod has applied.
typedef const char* (*EternalSonataGetBattleEnemyNameFn)(int slot);

// ---------------------------------------------------------------------------
// Acting on the battle
// ---------------------------------------------------------------------------

// The snapshot's can_win_now, for callers that want nothing else. 1, 0, or a
// negative error.
typedef int (*EternalSonataCanWinBattleNowFn)(void);

// Ends the current battle in the player's favour: takes every live enemy's
// health to zero and lets the game's own win detection run its normal victory,
// rewards and field transition.
//
// Returns ETERNALSONATA_BATTLE_QUEUED when accepted, or
// ETERNALSONATA_BATTLE_ERR_UNAVAILABLE if no battle is in progress. Queued
// means queued: the write is held back until a frame where a party member
// holds the turn and no action is resolving, because the game's own
// battle-over predicate only looks at the enemies' health on such a frame, and
// killing them while an enemy is acting wedges the battle instead of ending it
// (see src/battle_system.cpp). Pressing this during an enemy's turn is
// therefore safe; it simply takes effect once the turn comes back round. The
// request is dropped if that never happens within about fifteen seconds, or if
// the battle ends on its own first. Poll EternalSonataIsBattleActive to
// observe the result.
typedef int (*EternalSonataWinBattleFn)(void);

// Makes the results and level-up screens (fsm_state ENDING and the one after
// it) ignore the player's buttons for `milliseconds`, so a picture of what
// they show can be taken before a fast press moves them on. Timed screen
// changes still happen. 0 releases the hold; nothing else is affected.
typedef void (*EternalSonataHoldWrapUpScreensFn)(int milliseconds);

// Cuts the battle's opening flourish short and drops straight into play, by
// running the same routine the game's own skip button reaches. Valid only
// while fsm_state is ETERNALSONATA_BATTLE_FSM_INTRO; returns
// ETERNALSONATA_BATTLE_ERR_NOT_IN_INTRO otherwise.
//
// Returns ETERNALSONATA_BATTLE_QUEUED when accepted, but unlike a forced win
// this takes effect on the very next guest frame whatever point the intro has
// reached: it cuts the enemies' lines off mid-sentence just as readily as the
// party's. It also works on the story battles whose intros the game itself
// refuses to skip. An in-flight voice line still plays out over the start of
// the battle, exactly as it does when the game's own skip button is used.
typedef int (*EternalSonataSkipBattleIntroFn)(void);

// Sets a live party unit's current HP, in place, inside the battle. This
// writes the battle side's own raw current HP dword directly (see
// EternalSonataBattleUnit::hp), not the overworld party's stats: the two are
// separate copies for the length of a battle, and the overworld one is only
// overwritten from the battle's copy during the FSM's write-back step as the
// battle ends (see ETERNALSONATA_BATTLE_FSM_ENDING). Setting the overworld
// copy mid-battle therefore has no visible effect until the battle is already
// over, which is why this exists as its own entry point rather than reusing
// the party API's EternalSonataSetCharacterStats.
//
// `hp` is clamped to [0, hp_max]; hp_max itself is not settable here (the
// party API's stat editor is the place for that, and it is not a per-battle
// quantity the way current HP is). `slot` is 0-based within the party side
// and must be below the live party count, as with EternalSonataGetBattlePartyUnit.
//
// Returns ETERNALSONATA_BATTLE_OK, ETERNALSONATA_BATTLE_ERR_UNAVAILABLE if no
// battle is in progress, or ETERNALSONATA_BATTLE_ERR_INVALID_SLOT. This is a
// plain memory write with no turn-order hazard (nothing reads party HP the
// way the battle-over predicate reads enemy HP), so it takes effect
// immediately and is not queued.
typedef int (*EternalSonataSetBattlePartyHpFn)(int slot, int32_t hp);

// Sets a live enemy unit's current HP, in place. Writes both the raw current
// HP dword (EternalSonataBattleUnit::hp) and the cached current/max ratio the
// game keeps alongside it: the ratio, not the raw counter, is what every
// "is this enemy still up" check reads, including the battle-over predicate
// (see src/battle_system.cpp), so the two are kept in the same invariant the
// game itself maintains (hp_max * ratio == hp) rather than left to disagree.
//
// `hp` is clamped to [0, hp_max]. `slot` is 0-based within the enemy side and
// must be below the live enemy count.
//
// Returns ETERNALSONATA_BATTLE_OK, ETERNALSONATA_BATTLE_ERR_UNAVAILABLE, or
// ETERNALSONATA_BATTLE_ERR_INVALID_SLOT. This is a plain memory write and
// takes effect immediately, EXCEPT for driving an enemy to 0 HP during that
// same enemy's own turn: the battle-over predicate only scans enemy health on
// a frame where a party member holds the turn and no action is mid-resolution
// (see EternalSonataWinBattle, which queues for exactly that reason). Zeroing
// an enemy outside that window will not wedge the battle by itself as long as
// at least one enemy is left alive or the acting enemy's own turn is allowed
// to finish, but zeroing every live enemy this way reproduces the same hang
// EternalSonataWinBattle was written to avoid. Prefer EternalSonataWinBattle
// over calling this in a loop to end a battle.
typedef int (*EternalSonataSetBattleEnemyHpFn)(int slot, int32_t hp);

// Ends the current turn immediately, by advancing the FSM from state 12
// (playing) directly to state 13 (end of turn). State 13 waits for any
// mid-resolution action to finish on its own, then runs the game's normal
// end-of-turn passes (status effects, repositioning) and hands off to the
// next actor. Works on both party and enemy turns, even if an action is
// mid-resolution.
//
// Only valid while the FSM is in state 12 and someone is acting. Returns
// ETERNALSONATA_BATTLE_ERR_NOT_IN_TURN otherwise, so a UI can grey the button
// out when the preconditions are not met.
//
// This is a plain memory write (one dword into the FSM state field) and takes
// effect on the next guest frame.
typedef int (*EternalSonataSkipBattleTurnFn)(void);

// ---------------------------------------------------------------------------
// Unit positions
// ---------------------------------------------------------------------------
//
// Where a unit is standing, for either side. `side` is
// ETERNALSONATA_BATTLE_ACTOR_PARTY or ETERNALSONATA_BATTLE_ACTOR_ENEMY and
// `slot` is 0-based within that side, the same pair
// EternalSonataGetBattlePartyUnit / EternalSonataGetBattleEnemy take.
//
// Both sides' records carry a scene node id, and the battle shares its scene
// graph with the field, so this is the same transform the overworld API reads
// and writes for the field leader.
//
// The value is a snapshot taken once per guest frame, right after the battle
// state machine has run, so it already includes the frame's movement.
// Returns ETERNALSONATA_BATTLE_OK, ETERNALSONATA_BATTLE_ERR_UNAVAILABLE with
// `out` zeroed when no battle is in progress, or
// ETERNALSONATA_BATTLE_ERR_INVALID_SLOT (also for a unit whose node is not
// resolvable yet, which happens for a frame or two around battle start).
typedef int (*EternalSonataGetBattleUnitPositionFn)(
    int side, int slot, EternalSonataBattlePosition* out);

// Moves a unit. Queued onto the guest thread and applied on the next guest
// frame, the same way the overworld API's position setter is.
//
// The game keeps driving the unit: attack approaches, knockback and the
// end-of-turn repositioning pass all write the same transform, so a single
// call reads as a nudge that the unit walks back from. Call it every frame to
// pin a unit somewhere. Nothing here touches collision or the battle's own
// idea of who is in range, so a unit moved out of the arena will still act
// normally, just from further away.
//
// Returns ETERNALSONATA_BATTLE_QUEUED when accepted,
// ETERNALSONATA_BATTLE_ERR_UNAVAILABLE outside a battle,
// ETERNALSONATA_BATTLE_ERR_INVALID_SLOT, or
// ETERNALSONATA_BATTLE_ERR_INVALID_ARGUMENT for a null or non-finite position.
typedef int (*EternalSonataSetBattleUnitPositionFn)(
    int side, int slot, const EternalSonataBattlePosition* position);

// Which way a unit is facing. Same `side` and `slot` as the position getter,
// same once-per-frame snapshot, and the same return values.
typedef int (*EternalSonataGetBattleUnitFacingFn)(
    int side, int slot, EternalSonataBattleFacing* out);

// Turns a unit, by writing the euler rotation triple (radians) that
// EternalSonataBattleFacing::rotation reports. To aim by yaw alone, pass
// {0, yaw, 0} using the same convention that field reports.
//
// Queued and re-driven by the game exactly as the position setter is: turning
// towards a target is part of taking a turn, so a single call is a nudge and
// holding a unit at an angle means calling this every frame.
//
// Returns ETERNALSONATA_BATTLE_QUEUED when accepted, or the same errors the
// position setter returns.
typedef int (*EternalSonataSetBattleUnitFacingFn)(
    int side, int slot, const EternalSonataBattlePosition* rotation);

// ---------------------------------------------------------------------------
// Special attack controls (version 2)
// ---------------------------------------------------------------------------
//
// A character can have two special attacks per light and dark side. The 360
// switches Y to the second one after it is held for the hold time; the PS3
// fires Y on the press and picks the second one while R2 is held. These are
// the player's right_trigger_behavior and special_hold_time settings. A write
// here lasts for the session and is not saved to the player's settings.

enum {
  // ALT_SPECIAL on PS3 data, CAMERA on 360 data.
  ETERNALSONATA_BATTLE_RIGHT_TRIGGER_AUTO = 0,
  // The 360's own: RT switches the camera, holding Y picks the special.
  ETERNALSONATA_BATTLE_RIGHT_TRIGGER_CAMERA = 1,
  // The PS3's: RT held picks the second special, Y fires on the press.
  ETERNALSONATA_BATTLE_RIGHT_TRIGGER_ALT_SPECIAL = 2
};

// The setting, AUTO included.
typedef int (*EternalSonataGetRightTriggerBehaviorFn)(void);

// What AUTO resolves to on this run: CAMERA or ALT_SPECIAL.
typedef int (*EternalSonataGetEffectiveRightTriggerBehaviorFn)(void);

// Returns ETERNALSONATA_BATTLE_OK, or ETERNALSONATA_BATTLE_ERR_INVALID_ARGUMENT
// for a value outside the enum.
typedef int (*EternalSonataSetRightTriggerBehaviorFn)(int behavior);

// Seconds Y must be held for the second special in CAMERA mode, scaled like
// the rest of the battle clock. 0.5 as shipped.
typedef float (*EternalSonataGetSpecialHoldTimeFn)(void);

// Accepts 0.1 to 5.0. Returns ETERNALSONATA_BATTLE_OK, or
// ETERNALSONATA_BATTLE_ERR_INVALID_ARGUMENT.
typedef int (*EternalSonataSetSpecialHoldTimeFn)(float seconds);

#ifdef __cplusplus
}  // extern "C"
#endif
