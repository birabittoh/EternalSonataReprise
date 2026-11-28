// eternalsonata - Run on the field while the right trigger is held.
//
// sub_8216B898 steps a pad driven mover (sub_8216C068, pad index at +102): it
// ramps the speed at +352 by the accelerations at +144/+148/+152 from the
// start speed at +156 up to stick * +160, and sub_8216ABE0, called at its
// end, plays the walk and run motions at the fixed rate at +308. Scaling the
// speeds keeps the ramp times; the motion rate follows the actual speed over
// the vanilla one. sub_821742A0 drops the rate of a request for the motion
// already playing, so it is also written to the model directly.

#include "generated/eternalsonata_init.h"

#include <algorithm>
#include <bit>
#include <initializer_list>

#include <rex/cvar.h>
#include <rex/hook.h>

#include "room_presence.h"

// sub_82176CD8: scene handle id -> handle record, 0 when unregistered.
REX_IMPORT(__imp__sub_82176CD8, SceneHandleRecord, u32(u32, u32));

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
constexpr u32 kMoverHandle = 52u;
constexpr u32 kWalkMotion = 188u;
constexpr u32 kRunMotion = 192u;
constexpr u32 kMotionRate = 308u;
constexpr u32 kTopSpeed = 160u;
constexpr u32 kSpeed = 352u;
constexpr std::initializer_list<u32> kScaled = {144u, 148u, 152u, 156u, kTopSpeed};

// Scene handle record: +8 the scene object, whose +188 block holds the model;
// the model plays motion +412 on layer +1276, whose rate (44 byte records
// from +400, rate at +40) is copied from +1264 when the motion starts.
constexpr u32 kSceneHandleTable = 0x824CF500u;
constexpr u32 kRecordObject = 8u;
constexpr u32 kObjectMotionBlock = 188u;
constexpr u32 kObjectPlayMotionSlot = 352u;
constexpr u32 kObjectPlayMotion = 0x82171D08u;
constexpr u32 kModelMotion = 412u;
constexpr u32 kModelRate = 1264u;
constexpr u32 kModelLayer = 1276u;
constexpr u32 kModelLayers = 400u;
constexpr u32 kLayerStride = 44u;
constexpr u32 kLayerRate = 40u;
constexpr u32 kLayerCount = 10u;

// Set while a sub_8216B898 call is in flight, for sub_8216ABE0.
u32 g_step_mover = 0;
float g_step_scale = 1.0f;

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
  if (scale <= 1.0f) {
    __imp__sub_8216B898(ctx, base);
    return;
  }
  const bool running =
      !eternalsonata::GetRoomPresence().IsBattleActive() && RightTriggerHeld(base, mover);
  u32 saved[kScaled.size()];
  u32 i = 0;
  if (running) {
    for (u32 offset : kScaled) {
      saved[i] = REX_LOAD_U32(mover + offset);
      REX_STORE_U32(mover + offset, std::bit_cast<u32>(std::bit_cast<float>(saved[i]) * scale));
      ++i;
    }
  }
  g_step_mover = mover;
  g_step_scale = running ? scale : 1.0f;
  __imp__sub_8216B898(ctx, base);
  g_step_mover = 0;
  if (running) {
    i = 0;
    for (u32 offset : kScaled)
      REX_STORE_U32(mover + offset, saved[i++]);
  }
}

// f1 is the stick tilt, f2 the speed at +352.
REX_EXTERN(__imp__sub_8216ABE0);
REX_HOOK_RAW(sub_8216ABE0) {
  const u32 mover = ctx.r3.u32;
  if (mover != g_step_mover) {
    __imp__sub_8216ABE0(ctx, base);
    return;
  }
  const float stick = static_cast<float>(ctx.f1.f64);
  const float vanilla_top =
      std::bit_cast<float>(REX_LOAD_U32(mover + kTopSpeed)) / g_step_scale * stick;
  const float speed = std::bit_cast<float>(REX_LOAD_U32(mover + kSpeed));
  const float ratio = g_step_scale > 1.0f && vanilla_top > 0.0f
                          ? std::clamp(speed / vanilla_top, 1.0f, g_step_scale)
                          : 1.0f;
  const u32 saved = REX_LOAD_U32(mover + kMotionRate);
  const float rate = std::bit_cast<float>(saved) * ratio;
  REX_STORE_U32(mover + kMotionRate, std::bit_cast<u32>(rate));
  __imp__sub_8216ABE0(ctx, base);
  REX_STORE_U32(mover + kMotionRate, saved);

  const u32 record = SceneHandleRecord(kSceneHandleTable, REX_LOAD_U32(mover + kMoverHandle));
  const u32 object = record ? REX_LOAD_U32(record + kRecordObject) : 0;
  if (!object ||
      REX_LOAD_U32(REX_LOAD_U32(object) + kObjectPlayMotionSlot) != kObjectPlayMotion)
    return;
  const u32 model = REX_LOAD_U32(REX_LOAD_U32(object + kObjectMotionBlock));
  if (!model)
    return;
  const u32 motion = REX_LOAD_U32(model + kModelMotion);
  const u32 layer = REX_LOAD_U32(model + kModelLayer);
  if (layer >= kLayerCount ||
      (motion != REX_LOAD_U32(mover + kWalkMotion) && motion != REX_LOAD_U32(mover + kRunMotion)))
    return;
  const u32 layer_rate = model + kModelLayers + kLayerStride * layer + kLayerRate;
  // A paused layer stays paused.
  if (std::bit_cast<float>(REX_LOAD_U32(layer_rate)) <= 0.0f)
    return;
  REX_STORE_U32(model + kModelRate, std::bit_cast<u32>(rate));
  REX_STORE_U32(layer_rate, std::bit_cast<u32>(rate));
}
