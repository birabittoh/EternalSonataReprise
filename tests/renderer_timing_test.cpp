// Standalone tests. No game data, generated guest code or GPU required.
#include "present_pacing.h"
#include "d3d12_pipeline_recipe.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "timed_present.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <thread>
#include <vector>

namespace {
using namespace eternalsonata;

void Check(bool value, int line) {
  if (!value) {
    std::fprintf(stderr, "renderer timing test failed on line %d\n", line);
    std::abort();
  }
}
#define CHECK(x) Check(bool(x), __LINE__)

int calls = 0;
ScopedPresentPacer::Clock::time_point Count(bool timed) {
  ++calls;
  ScopedPresentPacer::BeforeSwap();  // no re-entry
  return timed ? ScopedPresentPacer::Clock::time_point{std::chrono::seconds(1)}
               : ScopedPresentPacer::Clock::time_point{};
}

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
  copy.samples = 4;
  CHECK(!PipelineRecipe::Capture(copy, again));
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

#ifdef _WIN32
void TestTimedPresent() {
  using namespace std::chrono_literals;
  using Clock = TimedPresent::Clock;
  TimedPresent worker;
  CHECK(worker.Drain());
  CHECK(!worker.Schedule(Clock::now(), {}));
  int flips = 0;
  const auto thread = std::this_thread::get_id();
  const auto due = Clock::now() + 2ms;
  const bool submitted = worker.Schedule(due, [&] {
    CHECK(std::this_thread::get_id() != thread && Clock::now() >= due);
    ++flips;
    return true;
  });
  if (!submitted) {
    // The high resolution timer is optional on older Windows versions.
    CHECK(!worker.Schedule(due, [] { return true; }));
    std::puts("SKIP: high resolution timer or worker unavailable");
    return;
  }
  CHECK(!worker.Schedule(due, [] { return false; }));
  CHECK(worker.Drain() && flips == 1);
  for (int i = 0; i < 2000; ++i) {
    CHECK(worker.Schedule(Clock::now() - 1ms, [&] { return (++flips & 1) != 0; }));
    CHECK(worker.Drain() == bool((i + 2) & 1));
    CHECK(worker.Drain() && flips == i + 2);
  }
  CHECK(worker.Schedule(Clock::now(), [&] { ++flips; return false; }));
  worker.Stop();
  CHECK(flips == 2002 && worker.Drain());
  CHECK(worker.Schedule(Clock::now(), [] { return true; }));
  CHECK(worker.Drain());
  std::puts("PASS: bounded timed present, drain, failure, shutdown and restart");
}
#endif

void TestPacing() {
  using namespace std::chrono_literals;
  using Clock = std::chrono::steady_clock;
  const Clock::time_point deadline{100ms};
  const auto period = 16666666ns;
  CHECK(NextFrameDeadline(deadline, deadline + 50us, period, true) == deadline + period);
  CHECK(NextFrameDeadline(deadline, deadline + 10ms, period, true) == deadline + 10ms + period);
  CHECK(NextFrameDeadline(deadline, deadline + 10ms, period, false) == deadline + period);
  CHECK(NextFrameDeadline(deadline, deadline + 250ms, period, true) == deadline + 250ms + period);
  CHECK(NextFrameDeadline(deadline, deadline + 1ms, period, true, true) == deadline + period);
  CHECK(NextFrameDeadline(deadline, deadline + 2ms, period, true, true) == deadline + 2ms + period);
  CHECK(NextFrameDeadline(deadline, deadline + 1ms, period, true) == deadline + 1ms + period);
  {
    ScopedPresentPacer outer(Count);
    CHECK(ScopedPresentPacer::Available());
    {
      ScopedPresentPacer disabled(nullptr);
      CHECK(!ScopedPresentPacer::Available());
      ScopedPresentPacer::BeforeSwap();
      CHECK(!disabled.consumed());
    }
    std::thread other([] {
      CHECK(!ScopedPresentPacer::Available());
      ScopedPresentPacer::BeforeSwap();
    });
    other.join();
    CHECK(!outer.consumed() && calls == 0);
    ScopedPresentPacer::BeforeSwap();
    ScopedPresentPacer::BeforeSwap();
    CHECK(outer.consumed() && calls == 1);
    CHECK(!ScopedPresentPacer::Available());
  }
  {
    ScopedPresentPacer skipped(Count);
    CHECK(!skipped.consumed());
  }
  ScopedPresentPacer::BeforeSwap();
  CHECK(!ScopedPresentPacer::Available());
  CHECK(calls == 1);
  {
    Clock::time_point target{};
    ScopedPresentPacer timed(Count);
    ScopedPresentPacer::BeforeSwap(&target);
    CHECK(timed.consumed() && target == Clock::time_point{1s} && calls == 2);
  }
  std::puts("PASS: one-shot, nested, skipped and cross-thread swaps, missed deadlines");
}
}  // namespace

int main() {
#ifdef _WIN32
  TestTimedPresent();
#endif
  TestRecipes();
  TestPacing();
}
