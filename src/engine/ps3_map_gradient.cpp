// eternalsonata - Map shading gradient colours from PS3 scripts.
//
// Field scripts set a map's model gradient through globals 0x8243C298 and
// 0x8243C29C (script symbols 530 and 531), read from colour arrays in their
// script image. The converter copies script images as they are, so on PS3
// data these words stay RGBA. Field loads and battle starts hand them to
// object queue command 75 (sub_821730B8), which copies them into the
// gradient that becomes VS c10/c11; read as ARGB, alpha lands in the shader
// output and every model drawn under it turns translucent.

#include "generated/eternalsonata_init.h"
#include "target.h"

#include <cstdint>

#include <rex/hook.h>

namespace {

uint32_t RgbaToArgb(uint32_t rgba) {
  return (rgba >> 8) | (rgba << 24);
}

}  // namespace

// (object, args): the two colours are args[0] and args[4], in a buffer the
// caller builds on its stack for this call.
REX_EXTERN(__imp__sub_821730B8);

REX_HOOK_RAW(sub_821730B8) {
  if (eternalsonata::IsPs3Target()) {
    const uint32_t args = ctx.r4.u32;
    REX_STORE_U32(args, RgbaToArgb(REX_LOAD_U32(args)));
    REX_STORE_U32(args + 16, RgbaToArgb(REX_LOAD_U32(args + 16)));
  }
  __imp__sub_821730B8(ctx, base);
}
