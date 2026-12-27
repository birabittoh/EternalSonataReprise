#pragma once

#include "native_renderer_state.h"

namespace eternalsonata {

// Decode the registers used in the host pipeline, identically for a live
// draw and a cached warm-up request. Dynamic values stay with the live draw.
inline void DecodeGuestPipelineState(GuestRenderState& state) {
  // RB_DEPTHCONTROL: stencil_enable +0, z_enable +1, z_write_enable +2,
  // zfunc +4 (3 bits).
  state.stencil_enabled = (state.depth_control & 1u) != 0;
  state.depth_enabled = ((state.depth_control >> 1) & 1u) != 0;
  state.depth_write = ((state.depth_control >> 2) & 1u) != 0;
  state.depth_func = GuestCompare((state.depth_control >> 4) & 7u);

  // RB_DEPTHCONTROL again, the stencil half: backface_enable +7, then per face
  // func +8, fail +11, zpass +14, zfail +17, and the back face's four at +20.
  state.stencil_backface_enabled = ((state.depth_control >> 7) & 1u) != 0;
  state.stencil_func = GuestCompare((state.depth_control >> 8) & 7u);
  state.stencil_fail_op = GuestStencilOp((state.depth_control >> 11) & 7u);
  state.stencil_zpass_op = GuestStencilOp((state.depth_control >> 14) & 7u);
  state.stencil_zfail_op = GuestStencilOp((state.depth_control >> 17) & 7u);
  if (state.stencil_backface_enabled) {
    state.stencil_func_bf = GuestCompare((state.depth_control >> 20) & 7u);
    state.stencil_fail_op_bf = GuestStencilOp((state.depth_control >> 23) & 7u);
    state.stencil_zpass_op_bf = GuestStencilOp((state.depth_control >> 26) & 7u);
    state.stencil_zfail_op_bf = GuestStencilOp((state.depth_control >> 29) & 7u);
  } else {
    state.stencil_func_bf = state.stencil_func;
    state.stencil_fail_op_bf = state.stencil_fail_op;
    state.stencil_zpass_op_bf = state.stencil_zpass_op;
    state.stencil_zfail_op_bf = state.stencil_zfail_op;
  }

  // RB_STENCILREFMASK: ref +0, read mask +8, write mask +16, a byte each.
  state.stencil_ref = state.stencil_ref_mask & 0xFFu;
  state.stencil_read_mask = (state.stencil_ref_mask >> 8) & 0xFFu;
  state.stencil_write_mask = (state.stencil_ref_mask >> 16) & 0xFFu;

  // PA_SU_SC_MODE_CNTL: cull_front +0, cull_back +1, face +2 where 0 means
  // front is counter clockwise and 1 means clockwise.
  state.cull_front = (state.mode_cntl & 1u) != 0;
  state.cull_back = ((state.mode_cntl >> 1) & 1u) != 0;
  state.front_is_clockwise = ((state.mode_cntl >> 2) & 1u) != 0;

  // RB_BLENDCONTROL: color_srcblend +0 (5 bits), color_comb_fcn +5 (3),
  // color_destblend +8 (5), then the alpha trio at +16, +21 and +24. There is
  // no enable bit: the hardware always blends, and "off" is spelled as
  // ONE * src + ZERO * dst with an ADD on both halves. Testing for that spelling
  // is how xenia's own pipeline cache decides whether to enable the host blend
  // unit, and it is also exactly Plume's RenderBlendDesc::Copy().
  const uint32_t src = state.blend_control & 0x1Fu;
  const uint32_t op = (state.blend_control >> 5) & 7u;
  const uint32_t dst = (state.blend_control >> 8) & 0x1Fu;
  const uint32_t src_a = (state.blend_control >> 16) & 0x1Fu;
  const uint32_t op_a = (state.blend_control >> 21) & 7u;
  const uint32_t dst_a = (state.blend_control >> 24) & 0x1Fu;
  state.blend_enabled = !(src == 1 && dst == 0 && op == 0 && src_a == 1 && dst_a == 0 && op_a == 0);

  // RB_COLOR_MASK: four bits per target, RGBA from bit 0.
  state.write_mask = state.color_mask & 0xFu;
}

}  // namespace eternalsonata
