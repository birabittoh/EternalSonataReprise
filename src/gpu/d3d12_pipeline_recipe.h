#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

#include "native_renderer_pipeline.h"
#include "pipeline_state_decode.h"

namespace eternalsonata {

// Bounded, versioned D3D12 warm-up hints. Store only fixed-width integers:
// no pointers, game assets, shader binaries or driver-specific blobs.
// Bits 4..5 store log2(sample count), bit 6 the effective alpha-to-coverage.
struct PipelineRecipe {
  static constexpr uint32_t kColor = 1, kDepth = 2, kSprite = 4, kState = 8;
  static constexpr uint32_t kSamplesShift = 4, kSamplesMask = 3u << kSamplesShift;
  static constexpr uint32_t kAlphaToCoverage = 1u << 6;
  static constexpr uint32_t kFlags =
      kColor | kDepth | kSprite | kState | kSamplesMask | kAlphaToCoverage;

  uint32_t vs = 0, ps = 0, primitive = 0, flags = 0;
  uint32_t depth = 0, blend = 0, mode = 0, mask = 0, stencil = 0;
  uint32_t strides[kMaxPipelineStreams] = {};
  uint32_t count = 0;
  struct Element {
    uint32_t stream_offset = 0, type = 0, semantic = 0;
    bool operator==(const Element&) const = default;
  };
  Element elements[kMaxVertexElements] = {};
  bool operator==(const PipelineRecipe&) const = default;

  bool Valid() const {
    if (vs >= d3d::kShaderTableEntries || ps >= d3d::kShaderTableEntries ||
        count > kMaxVertexElements || !count || (flags & ~kFlags) || !(flags & (kColor | kDepth)) ||
        ((flags & kAlphaToCoverage) &&
         (!(flags & kSamplesMask) || !(flags & kColor) || !(flags & kState))) ||
        // Keep in sync with MapTopology, including battle fans and quads.
        ((primitive < 1 || primitive > 6) && primitive != 8 && primitive != 13))
      return false;
    for (uint32_t i = 0; i < count; ++i) {
      const Element& e = elements[i];
      const uint32_t stream = e.stream_offset & 0xFFFF;
      if (stream >= kMaxPipelineStreams || (e.stream_offset >> 16) > 2047 ||
          strides[stream] > 2048 || (e.semantic & 255) > 13 || e.semantic > 0xFFF)
        return false;
    }
    return true;
  }

  static bool Capture(const PipelineRequest& r, PipelineRecipe& out) {
    if (!r.declaration || r.declaration->truncated || !std::has_single_bit(r.samples) ||
        r.samples > 8 || r.declaration->element_count > kMaxVertexElements)
      return false;
    const auto& state = r.state;
    out = {};
    out.vs = uint32_t(r.vertex_slot);
    out.ps = uint32_t(r.pixel_slot);
    out.primitive = r.primitive_type;
    out.flags = (r.has_color_target ? kColor : 0u) | (r.has_depth_target ? kDepth : 0u) |
                (r.sprite_batch ? kSprite : 0u) | (state.valid ? kState : 0u) |
                (r.AlphaToCoverage() ? kAlphaToCoverage : 0u) |
                (uint32_t(std::countr_zero(r.samples)) << kSamplesShift);
    if (state.valid) {
      out.depth = state.depth_control;
      out.blend = state.blend_control;
      out.mode = state.mode_cntl;
      out.mask = state.color_mask;
      out.stencil = state.stencil_enabled ? state.stencil_ref_mask & ~0xFFu : 0;
    }
    out.count = r.declaration->element_count;
    for (uint32_t i = 0; i < out.count; ++i) {
      const auto& e = r.declaration->elements[i];
      if (e.stream >= kMaxPipelineStreams)
        return false;
      out.strides[e.stream] = r.strides[e.stream];
      out.elements[i] = {uint32_t(e.stream) | (uint32_t(e.offset) << 16), e.type,
                         uint32_t(e.usage) | (uint32_t(e.usage_index) << 8)};
    }
    return out.Valid();
  }

  bool Restore(PipelineRequest& r, VertexDeclaration& decl) const {
    if (!Valid())
      return false;
    r = {};
    decl = {};
    r.vertex_slot = int(vs);
    r.pixel_slot = int(ps);
    r.primitive_type = primitive;
    r.has_color_target = (flags & kColor) != 0;
    r.has_depth_target = (flags & kDepth) != 0;
    r.samples = 1u << ((flags & kSamplesMask) >> kSamplesShift);
    r.sprite_batch = (flags & kSprite) != 0;
    if (flags & kState) {
      auto& s = r.state;
      s.valid = true;
      s.color_control = (flags & kAlphaToCoverage) ? 0x10u : 0u;
      s.depth_control = depth;
      s.blend_control = blend;
      s.mode_cntl = mode;
      s.color_mask = mask;
      s.stencil_ref_mask = stencil;
      DecodeGuestPipelineState(s);
    }
    r.declaration = &decl;
    decl.element_count = count;
    for (uint32_t i = 0; i < count; ++i) {
      const Element& e = elements[i];
      const auto stream = uint16_t(e.stream_offset);
      r.strides[stream] = strides[stream];
      decl.elements[i] = VertexElement{stream, uint16_t(e.stream_offset >> 16), e.type,
                                       uint8_t(e.semantic), uint8_t(e.semantic >> 8)};
    }
    return true;
  }
};

static_assert(std::is_trivially_copyable_v<PipelineRecipe>);
static_assert(sizeof(PipelineRecipe) == sizeof(uint32_t) *
                  (10 + kMaxPipelineStreams + 3 * kMaxVertexElements));
inline constexpr size_t kPipelineRecipeLimit = 1024;
inline constexpr uint32_t kRecipeMagic = 0x31505345u;  // "ESP1" on Windows
inline constexpr size_t kPipelineRecipeMaxBytes =
    2 * sizeof(uint32_t) + kPipelineRecipeLimit * sizeof(PipelineRecipe);

// A predicate because MSVC's vectorized std::find rejects this size under clang.
inline auto FindRecipe(const std::vector<PipelineRecipe>& recipes, const PipelineRecipe& recipe) {
  return std::find_if(recipes.begin(), recipes.end(),
                      [&](const PipelineRecipe& other) { return other == recipe; });
}

// Oldest first. Update only on the first real use of a prepared object or
// after creating a new one, never on the per-draw lookup path. A full cache
// must continue learning when the player enters a new area.
inline bool RememberRecipe(std::vector<PipelineRecipe>& recipes, PipelineRecipe recipe) {
  const auto it = FindRecipe(recipes, recipe);
  const bool added = it == recipes.end();
  if (!added)
    recipes.erase(it);
  else if (recipes.size() == kPipelineRecipeLimit)
    recipes.erase(recipes.begin());
  recipes.push_back(recipe);
  return added;
}

inline bool ReadRecipes(const std::vector<uint8_t>& data, std::vector<PipelineRecipe>& result) {
  uint32_t header[2]{};
  if (data.size() < sizeof(header) || data.size() > kPipelineRecipeMaxBytes)
    return false;
  std::memcpy(header, data.data(), sizeof(header));
  if (header[0] != kRecipeMagic || !header[1] || header[1] > kPipelineRecipeLimit ||
      data.size() != sizeof(header) + header[1] * sizeof(PipelineRecipe))
    return false;
  std::vector<PipelineRecipe> recipes(header[1]);
  std::memcpy(recipes.data(), data.data() + sizeof(header), data.size() - sizeof(header));
  for (const auto& recipe : recipes)
    if (!recipe.Valid())
      return false;
  result.swap(recipes);
  return true;
}

inline bool WriteRecipes(const std::vector<PipelineRecipe>& recipes, std::vector<uint8_t>& out) {
  if (recipes.empty() || recipes.size() > kPipelineRecipeLimit)
    return false;
  const uint32_t header[] = {kRecipeMagic, uint32_t(recipes.size())};
  out.resize(sizeof(header) + recipes.size() * sizeof(PipelineRecipe));
  std::memcpy(out.data(), header, sizeof(header));
  std::memcpy(out.data() + sizeof(header), recipes.data(), recipes.size() * sizeof(PipelineRecipe));
  return true;
}

}  // namespace eternalsonata
