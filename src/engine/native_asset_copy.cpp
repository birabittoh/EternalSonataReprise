// Fast paths for stored file chunks and PS3 texture byte order. Leave the
// loader jobs, queue order, read completion and battle readiness untouched.
#include "generated/eternalsonata_init.h"

#include <cstring>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/ppc/stack.h>

#include "native_asset_copy.h"

REXCVAR_DEFINE_BOOL(native_asset_copy, true, "Eternal Sonata",
                    "Use bulk copies for stored guest files and contiguous PS3 texture words.");

namespace copy = eternalsonata::asset_copy;

REX_EXTERN(__imp__sub_8210E260);
REX_EXTERN(__imp__sub_822A5BD8);

// The guest decoder's input is a streaming window. On short reads it must
// consume only the available prefix and return zero so the reader continues.
// Every compressed format, including the range-only variant, stays with the
// original decoder. See docs/asset-formats.md and async_load_order.cpp.
REX_HOOK_RAW(sub_8210E260) {
  const u32 state = ctx.r3.u32;
  if (REXCVAR_GET(native_asset_copy) && copy::Within(state, 45, 0x82000000u, 0x83000000u)) {
    // Use the guest's own lock and the same stack layout as the decoder.
    // The reader can refill the input as soon as the release completes.
    PPCContext call = ctx;
    const u32 frame = call.r1.u32 - 128;
    rex::ppc::stack_bounds_check(call, base, frame);
    REX_STORE_U32(frame, call.r1.u32);
    call.r1.u64 = frame;
    call.r3.u64 = frame + 80;
    call.r4.u64 = state;
    sub_82109618(call, base);
    copy::Chunk chunk{REX_LOAD_U32(state + 24), REX_LOAD_U32(state + 28),
                      REX_LOAD_U32(state + 32), REX_LOAD_U32(state + 40)};
    const u32 bytes = chunk.Bytes(REX_LOAD_U8(state + 44));
    if (bytes) {
      std::memcpy(REX_RAW_ADDR(chunk.destination), REX_RAW_ADDR(chunk.source), bytes);
      chunk.Advance(bytes);
      REX_STORE_U32(state + 24, chunk.source);
      REX_STORE_U32(state + 28, chunk.destination);
      REX_STORE_U32(state + 32, chunk.available);
      REX_STORE_U32(state + 40, chunk.remaining);
    }
    call.r3.u64 = frame + 80;
    sub_82109670(call, base);
    if (bytes) {
      ctx.r3.u64 = chunk.remaining == 0;
      return;
    }
  }
  __imp__sub_8210E260(ctx, base);
}

// D3DX image load, one contiguous span. Other strides, formats, in-place
// operations and uncertain mappings retain the original overlap handling.
REX_HOOK_RAW(sub_822A5BD8) {
  const u32 destination = ctx.r3.u32, source = ctx.r4.u32;
  if (copy::CanSwap16(destination, source, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32) &&
      REXCVAR_GET(native_asset_copy)) {
    copy::Swap16(REX_RAW_ADDR(destination), REX_RAW_ADDR(source), ctx.r7.u32);
    ctx.r3.u64 = destination;
    return;
  }
  __imp__sub_822A5BD8(ctx, base);
}
