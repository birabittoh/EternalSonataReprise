// eternalsonata - ReXGlue Recompiled Project
//
// See native_renderer_state.h. Decoding only: nothing here touches the backend.

#include "native_renderer_state.h"
#include "pipeline_state_decode.h"

#include <cstring>

#include "generated/eternalsonata_init.h"
#include "native_renderer_d3d.h"

namespace eternalsonata {
namespace {

// The context register shadows, from the dirty state map in
// eternalsonata_config.toml. Each block is contiguous and ascending in register
// order, so a register's shadow offset is base + 4 * (reg - first_reg).
//
// Verified anchors, both from decompiled setters: PA_SU_SC_MODE_CNTL (0x2205)
// is device+10440, which is 10420 + 4*5, and RB_ALPHA_REF (0x210E) is
// device+10372, which is 10316 + 4*14.
constexpr uint32_t kShadow2200 = 10420;  // 0x2200..0x220B
constexpr uint32_t kShadow2100 = 10316;  // 0x2100..0x2114
constexpr uint32_t kShadow2180 = 10400;  // 0x2180..0x2184
constexpr uint32_t kShadow2280 = 10468;  // 0x2280..0x2294

constexpr uint32_t Reg2200(uint32_t reg) { return kShadow2200 + 4 * (reg - 0x2200); }
constexpr uint32_t Reg2100(uint32_t reg) { return kShadow2100 + 4 * (reg - 0x2100); }
constexpr uint32_t Reg2180(uint32_t reg) { return kShadow2180 + 4 * (reg - 0x2180); }
constexpr uint32_t Reg2280(uint32_t reg) { return kShadow2280 + 4 * (reg - 0x2280); }

}  // namespace

GuestRenderState ReadGuestRenderState(uint8_t* base, uint32_t device) {
  GuestRenderState state;
  if (base == nullptr || device == 0)
    return state;

  state.depth_control = REX_LOAD_U32(device + Reg2200(0x2200));  // RB_DEPTHCONTROL
  state.blend_control = REX_LOAD_U32(device + Reg2200(0x2201));  // RB_BLENDCONTROL0
  state.color_control = REX_LOAD_U32(device + Reg2200(0x2202));  // RB_COLORCONTROL
  state.mode_cntl = REX_LOAD_U32(device + Reg2200(0x2205));      // PA_SU_SC_MODE_CNTL
  state.color_mask = REX_LOAD_U32(device + Reg2100(0x2104));     // RB_COLOR_MASK

  const uint32_t alpha_ref_bits = REX_LOAD_U32(device + Reg2100(0x210E));  // RB_ALPHA_REF
  std::memcpy(&state.alpha_ref, &alpha_ref_bits, sizeof(float));

  state.stencil_ref_mask = REX_LOAD_U32(device + Reg2100(0x210D));
  DecodeGuestPipelineState(state);

  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t bits = REX_LOAD_U32(device + Reg2100(0x2105 + i));
    std::memcpy(&state.blend_factor[i], &bits, sizeof(float));
  }

  // RB_COLORCONTROL: alpha_func +0 (3 bits), alpha_test_enable +3,
  // alpha_to_mask_enable +4.
  state.alpha_func = GuestCompare(state.color_control & 7u);
  state.alpha_test_enabled = ((state.color_control >> 3) & 1u) != 0;
  state.alpha_to_mask_enabled = ((state.color_control >> 4) & 1u) != 0;

  // SQ_PROGRAM_CNTL: param_gen +18. SQ_CONTEXT_MISC: param_gen_pos +8, a byte.
  const uint32_t program_cntl = REX_LOAD_U32(device + Reg2180(0x2180));
  const uint32_t context_misc = REX_LOAD_U32(device + Reg2180(0x2181));
  state.param_gen_enabled = ((program_cntl >> 18) & 1u) != 0;
  state.param_gen_pos = (context_misc >> 8) & 0xFFu;

  // PA_SU_POINT_SIZE: height +0, width +16, each a half extent in 12.4 fixed
  // point. Doubled back to a diameter so the expansion's one multiply by
  // the reciprocal viewport extent produces a clip space radius.
  const uint32_t point_size = REX_LOAD_U32(device + Reg2280(0x2280));
  state.point_diameter_y = float(point_size & 0xFFFFu) * (2.0f / 16.0f);
  state.point_diameter_x = float((point_size >> 16) & 0xFFFFu) * (2.0f / 16.0f);

  // PA_SU_POINT_MINMAX: min_size +0, max_size +16, same units.
  const uint32_t point_minmax = REX_LOAD_U32(device + Reg2280(0x2281));
  state.point_diameter_min = float(point_minmax & 0xFFFFu) * (2.0f / 16.0f);
  state.point_diameter_max = float((point_minmax >> 16) & 0xFFFFu) * (2.0f / 16.0f);

  state.valid = true;
  return state;
}

GuestSamplerState DecodeSamplerState(const uint32_t words[6]) {
  GuestSamplerState state;

  // dword_0: clamp_x +10, clamp_y +13, clamp_z +16, three bits each.
  state.clamp_x = (words[0] >> 10) & 7u;
  state.clamp_y = (words[0] >> 13) & 7u;
  state.clamp_z = (words[0] >> 16) & 7u;

  // dword_3: mag_filter +19, min_filter +21, mip_filter +23, two bits each,
  // aniso_filter +25, three bits. These are the fields the min and mag filter
  // setters read-modify-write, which is the cross check on the offsets.
  state.mag_filter = (words[3] >> 19) & 3u;
  state.min_filter = (words[3] >> 21) & 3u;
  state.mip_filter = (words[3] >> 23) & 3u;
  state.aniso = (words[3] >> 25) & 7u;

  // dword_4: lod_bias +12, a 10 bit signed field with 5 fractional bits, which
  // is the field 0x8225AF40 writes as the argument times 32.
  const uint32_t raw_bias = (words[4] >> 12) & 0x3FFu;
  const int32_t bias = (raw_bias & 0x200u) != 0 ? int32_t(raw_bias) - 1024 : int32_t(raw_bias);
  state.lod_bias = float(bias) / 32.0f;

  // dword_5: border_color +0, two bits.
  state.border_color = words[5] & 3u;

  return state;
}

uint64_t GuestSamplerKey(const GuestSamplerState& state) {
  // The lod bias is quantised by the hardware field it came out of, so the raw
  // 10 bit value is an exact key rather than a float comparison.
  const uint64_t bias = uint64_t(int64_t(state.lod_bias * 32.0f) & 0x3FF);
  return uint64_t(state.min_filter) | (uint64_t(state.mag_filter) << 2) |
         (uint64_t(state.mip_filter) << 4) | (uint64_t(state.clamp_x) << 6) |
         (uint64_t(state.clamp_y) << 9) | (uint64_t(state.clamp_z) << 12) |
         (uint64_t(state.aniso) << 15) | (uint64_t(state.border_color) << 18) | (bias << 20);
}

}  // namespace eternalsonata
