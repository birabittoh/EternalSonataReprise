// eternalsonata - Run on the field while the right trigger is held.
//
// sub_8216B898 steps a pad driven mover (sub_8216C068, pad index at +102): it
// ramps the speed at +352 by the accelerations at +144/+148/+152 from the
// start speed at +156 up to stick * +160, and sub_8216ABE0, called at its
// end, plays the walk and run motions at the rate at +308. Scaling all of
// them for the call keeps the ramp times and the stride matched to the speed.

#include "generated/eternalsonata_init.h"

#include <bit>
#include <initializer_list>

#include <rex/cvar.h>
#include <rex/hook.h>

#include "room_presence.h"

REXCVAR_DEFINE_DOUBLE(run_speed_multiplier, 2.0, "Eternal Sonata",
                      "Field movement speed while the right trigger is held, 1 to disable")
    .range(1.0, 4.0)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace {

constexpr u32 kPadRecords = 0x824BB418u;
constexpr u32 kPadStride = 464u;
constexpr u32 kPadCount = 4u;
constexpr u32 kPadConnected = 2u;  // byte
constexpr u32 kPadHeld = 0x1A8u;
constexpr u32 kRightTriggerBit = 0x2000000u;

constexpr u32 kMoverPad = 102u;  // byte
constexpr u32 kMotionRate = 308u;
constexpr std::initializer_list<u32> kScaled = {144u, 148u, 152u, 156u, 160u, kMotionRate};

// sub_8216A308's pad choice: the mover's pad, or the first connected one.
bool RightTriggerHeld(u8* base, u32 mover) {
  u32 pad = REX_LOAD_U8(mover + kMoverPad);
  if (pad >= kPadCount || !REX_LOAD_U8(kPadRecords + kPadStride * pad + kPadConnected)) {
    pad = 0;
    while (pad < kPadCount && !REX_LOAD_U8(kPadRecords + kPadStride * pad + kPadConnected))
      ++pad;
    if (pad == kPadCount)
      return false;
  }
  return (REX_LOAD_U32(kPadRecords + kPadStride * pad + kPadHeld) & kRightTriggerBit) != 0;
}

}  // namespace

REX_EXTERN(__imp__sub_8216B898);
REX_HOOK_RAW(sub_8216B898) {
  const u32 mover = ctx.r3.u32;
  const auto scale = static_cast<float>(REXCVAR_GET(run_speed_multiplier));
  if (scale <= 1.0f || eternalsonata::GetRoomPresence().IsBattleActive() ||
      !RightTriggerHeld(base, mover)) {
    __imp__sub_8216B898(ctx, base);
    return;
  }
  u32 saved[6];
  u32 i = 0;
  for (u32 offset : kScaled) {
    saved[i] = REX_LOAD_U32(mover + offset);
    REX_STORE_U32(mover + offset, std::bit_cast<u32>(std::bit_cast<float>(saved[i]) * scale));
    ++i;
  }
  __imp__sub_8216B898(ctx, base);
  i = 0;
  for (u32 offset : kScaled)
    REX_STORE_U32(mover + offset, saved[i++]);
}
