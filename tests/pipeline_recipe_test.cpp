#include "d3d12_pipeline_recipe.h"

#include <cstdio>
#include <cstdlib>

namespace {
using namespace eternalsonata;

void Check(bool value, int line) {
  if (!value) {
    std::fprintf(stderr, "pipeline recipe test failed on line %d\n", line);
    std::abort();
  }
}
#define CHECK(x) Check(bool(x), __LINE__)

void TestRecipes() {
  PipelineRequest r{};
  VertexDeclaration decl{};
  r.vertex_slot = 1;
  r.pixel_slot = 3;
  r.primitive_type = 4;
  r.has_color_target = true;
  r.has_depth_target = true;
  r.strides[0] = 20;
  r.strides[15] = 96;  // Unused and not part of the layout.
  decl.element_count = 2;
  decl.elements[0] = VertexElement{0, 0, 57, 0, 0};
  decl.elements[1] = VertexElement{0, 12, 38, 5, 0};
  r.declaration = &decl;
  r.state.valid = true;
  r.state.depth_control = 0x37;
  r.state.color_mask = 0xB;
  r.state.blend_control = 0x00010001;
  r.state.stencil_ref_mask = 0x12AB05;
  DecodeGuestPipelineState(r.state);
  PipelineRecipe input{}, again{};
  CHECK(PipelineRecipe::Capture(r, input));
  CHECK(input.strides[15] == 0 && input.stencil == 0x12AB00);
  std::vector<uint8_t> bytes;
  CHECK(WriteRecipes({input}, bytes));
  std::vector<PipelineRecipe> loaded;
  CHECK(ReadRecipes(bytes, loaded));
  CHECK(loaded.size() == 1 && loaded[0] == input);
  PipelineRequest copy{};
  VertexDeclaration layout{};
  CHECK(loaded[0].Restore(copy, layout));
  CHECK(layout.identity == 0 && layout.elements[1].offset == 12);
  CHECK(copy.state.depth_enabled && copy.state.depth_write && copy.state.stencil_enabled);
  CHECK(copy.state.stencil_read_mask == 0xAB && copy.state.stencil_write_mask == 0x12);
  CHECK(copy.state.write_mask == 0xB && !copy.state.blend_enabled);
  CHECK(PipelineRecipe::Capture(copy, again) && again == input);
  layout.elements[1].offset = 16;
  CHECK(PipelineRecipe::Capture(copy, again) && !(again == input));
  for (uint32_t samples : {1u, 2u, 4u, 8u}) {
    for (bool alpha_test : {false, true}) {
      auto ms = r;
      ms.samples = samples;
      ms.state.color_control = alpha_test ? 0x10 : 0;
      PipelineRecipe variant;
      CHECK(PipelineRecipe::Capture(ms, variant));
      CHECK((variant == input) == (samples == 1));
      CHECK(variant.Restore(copy, layout));
      CHECK(copy.samples == samples);
      CHECK(bool(copy.state.color_control & 0x10) == (alpha_test && samples > 1));
      CHECK(PipelineRecipe::Capture(copy, again) && again == variant);
    }
  }
  for (uint32_t invalid : {0u, 3u, 16u}) {
    copy.samples = invalid;
    CHECK(!PipelineRecipe::Capture(copy, again));
  }
  auto invalid = input;
  invalid.flags |= PipelineRecipe::kAlphaToCoverage;
  CHECK(!invalid.Valid());
  invalid.flags = input.flags | 0x80;
  CHECK(!invalid.Valid());
  auto depth = r;
  depth.has_color_target = false;
  depth.samples = 4;
  depth.state.color_control = 0x10;
  CHECK(!depth.AlphaToCoverage() && PipelineRecipe::Capture(depth, again));
  CHECK(again.Restore(copy, layout) && !copy.AlphaToCoverage());
  again.flags |= PipelineRecipe::kAlphaToCoverage;
  CHECK(!again.Valid());
  for (size_t end = 0; end < bytes.size(); ++end)
    CHECK(!ReadRecipes(std::vector<uint8_t>(bytes.begin(), bytes.begin() + end), loaded));
  bytes[0] ^= 0x80;
  CHECK(!ReadRecipes(bytes, loaded));
  bytes[0] ^= 0x80;
  bytes.push_back(0);
  CHECK(!ReadRecipes(bytes, loaded));
  CHECK(!WriteRecipes(std::vector<PipelineRecipe>(kPipelineRecipeLimit + 1), bytes));
  for (uint32_t invalid : {kMaxPipelineStreams, 0xFFFFu}) {
    auto bad = input;
    bad.elements[0].stream_offset = invalid;
    CHECK(!bad.Restore(copy, layout));
    CHECK(WriteRecipes({bad}, bytes) && !ReadRecipes(bytes, loaded));
  }
  auto bad = input;
  bad.count = kMaxVertexElements + 1;
  CHECK(!bad.Restore(copy, layout));
  bad = input;
  bad.vs = d3d::kShaderTableEntries;
  CHECK(!bad.Restore(copy, layout));
  CHECK(loaded.size() == 1 && loaded[0] == input);
  loaded.clear();
  for (uint32_t primitive = 0; primitive < 16; ++primitive) {
    auto next = input;
    next.primitive = primitive;
    const bool supported = (primitive >= 1 && primitive <= 6) || primitive == 8 || primitive == 13;
    CHECK(next.Restore(copy, layout) == supported);
    if (supported)
      CHECK(PipelineRecipe::Capture(copy, again) && again == next);
  }
  for (uint32_t i = 0; i < kPipelineRecipeLimit; ++i) {
    auto next = input;
    next.mode = i;
    CHECK(RememberRecipe(loaded, next));
  }
  CHECK(!RememberRecipe(loaded, loaded.front()));
  CHECK(loaded.size() == kPipelineRecipeLimit && loaded.back().mode == 0);
  auto newest = input;
  newest.mode = uint32_t(kPipelineRecipeLimit);
  CHECK(RememberRecipe(loaded, newest));
  CHECK(loaded.size() == kPipelineRecipeLimit && loaded.front().mode == 2);
  CHECK(loaded.back() == newest && loaded[loaded.size() - 2].mode == 0);
  std::vector<PipelineRecipe> full;
  CHECK(WriteRecipes(loaded, bytes) && bytes.size() == kPipelineRecipeMaxBytes);
  CHECK(ReadRecipes(bytes, full) && full == loaded);
  bytes.push_back(0);
  CHECK(!ReadRecipes(bytes, full) && full == loaded);
  std::puts("PASS: pipeline state round trip, mismatches, truncation, invalid indices and bounds");
}

}  // namespace

int main() {
  TestRecipes();
}
