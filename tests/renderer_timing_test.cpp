// Standalone tests. No game data, generated guest code or GPU required.
#include "present_pacing.h"
#include "native_asset_copy.h"
#include "d3d12_pipeline_recipe.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "timed_present.h"
#include "texture_guest_pages.h"
#include "texture_layout.h"
#include "texture_upload_arena.h"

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

// Scalar reference from v1.4.0. Keep the per-block swizzle independent
// of the grouped copy implementation.
uint32_t ReferenceOffset(uint32_t bx, uint32_t by, uint32_t pitch, uint32_t log2) {
  const uint32_t outer = ((by >> 5) * pitch + (bx >> 5)) << 6;
  const uint32_t inner = (((by >> 1) & 7) << 3) | (bx & 7);
  const uint32_t oib = (outer | inner) << log2;
  const uint32_t bank = (by >> 4) & 1;
  const uint32_t pipe = ((bx >> 3) & 3) ^ (((by >> 3) & 1) << 1);
  return ((by & 1) << 4) | (pipe << 6) | (bank << 11) | (oib & 15) |
         (((oib >> 4) & 1) << 5) | (((oib >> 5) & 7) << 8) | ((oib >> 8) << 12);
}

#ifdef _WIN32
void TestGuestPages() {
  SYSTEM_INFO system{};
  GetSystemInfo(&system);
  const size_t page = system.dwPageSize;
  const size_t count = 160;
  auto* ptr = static_cast<uint8_t*>(VirtualAlloc(nullptr, page * count, MEM_RESERVE, PAGE_NOACCESS));
  CHECK(ptr != nullptr);
  CHECK(!texture_pages::WatchIntact(ptr, page));
  CHECK(!texture_pages::WatchIntact(nullptr, page));
  CHECK(!texture_pages::WatchIntact(ptr, 0));
  CHECK(texture_pages::ReadableBytes(ptr, 1) == 0);
  CHECK(VirtualAlloc(ptr, 150 * page, MEM_COMMIT, PAGE_READWRITE) == ptr);
  CHECK(texture_pages::ReadableBytes(ptr + 13, page * 150) == 150 * page - 13);
  std::memset(ptr, 0x5A, 150 * page);
  CHECK(texture_pages::ReadableBytes(nullptr, page) == 0);
  CHECK(texture_pages::ReadableBytes(ptr, 0) == 0);
  CHECK(texture_pages::ReadableBytes(ptr + 15, 150 * page - 15) == 150 * page - 15);
  DWORD old = 0;
  CHECK(VirtualProtect(ptr, 150 * page, PAGE_NOACCESS, &old));
  CHECK(texture_pages::WatchIntact(ptr, 150 * page));
  CHECK(!texture_pages::WatchIntact(ptr, 151 * page));
  CHECK(VirtualProtect(ptr + 65 * page, page, PAGE_READWRITE, &old));
  CHECK(!texture_pages::WatchIntact(ptr, 150 * page));
  CHECK(texture_pages::WatchIntact(ptr, 65 * page));
  CHECK(texture_pages::WatchIntact(ptr + 66 * page, 84 * page));
  CHECK(VirtualProtect(ptr, 150 * page, PAGE_READWRITE, &old));
  for (size_t index : {0u, 1u, 63u, 64u, 65u, 127u, 149u}) {
    auto* at = ptr + index * page;
    CHECK(VirtualProtect(at, page, PAGE_READONLY, &old));
    CHECK(!texture_pages::ResidentAccess<true>(ptr, 150 * page));
    CHECK(texture_pages::ReadableBytes(ptr + 15, 150 * page - 15) == 150 * page - 15);
    for (DWORD protection : {DWORD(PAGE_NOACCESS), DWORD(PAGE_READWRITE | PAGE_GUARD)}) {
      CHECK(VirtualProtect(at, page, protection, &old));
      CHECK(!texture_pages::ResidentAccess(ptr, 150 * page));
      CHECK(!texture_pages::ResidentAccess<true>(ptr, 150 * page));
      CHECK(texture_pages::ReadableBytes(ptr, 150 * page) == index * page);
      CHECK(texture_pages::ReadableBytes(ptr + 7, 150 * page - 7) == (index ? index * page - 7 : 0));
      CHECK(texture_pages::ReadableBytes(at + 1, 1) == 0);
      if (index)
        CHECK(texture_pages::ReadableBytes(at - 15, 16) == 15);
      MEMORY_BASIC_INFORMATION info{};
      CHECK(VirtualQuery(at, &info, sizeof(info)) && info.Protect == protection);
      CHECK(VirtualProtect(at, page, PAGE_READWRITE, &old));
      *at = 0x55;
    }
  }
  CHECK(VirtualFree(ptr + 87 * page, page, MEM_DECOMMIT));
  CHECK(!texture_pages::ResidentAccess<true>(ptr, 150 * page));
  CHECK(texture_pages::ReadableBytes(ptr, 150 * page) == 87 * page);
  CHECK(VirtualFree(ptr, 0, MEM_RELEASE));
  std::puts("PASS: resident, cold, protected, guard, reserved and decommitted page boundaries");
}
#endif

void TestLayout() {
  std::mt19937 rng(20261226);
  std::vector<uint8_t> src(4 << 20);
  for (auto& v : src)
    v = uint8_t(rng());
  size_t cases = 0;
  for (uint32_t lg = 0; lg <= 4; ++lg) {
    const uint32_t bytes = 1u << lg;
    for (uint32_t test = 0; test < 1200; ++test) {
      const uint32_t w = test < 64 ? test + 1 : 1 + rng() % 255;
      const uint32_t h = 1 + rng() % 96;
      const uint32_t x = rng() % 64, y = rng() % 64;
      const uint32_t pitch = (x + w + 31) / 32 + rng() % 3;
      const uint32_t stride = w * bytes + rng() % 257;
      std::vector<uint8_t> expected(size_t(stride) * h + 32, 0xCD);
      auto actual = expected;
      uint64_t last = 0;
      for (uint32_t j = 0; j < h; ++j) {
        for (uint32_t i = 0; i < w; ++i) {
          auto offset = ReferenceOffset(x + i, y + j, pitch, lg);
          last = std::max(last, uint64_t(offset) + bytes);
          CHECK(last <= src.size());
          std::memcpy(expected.data() + 11 + j * stride + i * bytes, src.data() + offset, bytes);
        }
      }
      auto run = [&](uint64_t extent, uint32_t row) {
        return texture_layout::Untile(src.data(), extent, actual.data() + 11, row, w, h, pitch,
                                      bytes, x, y);
      };
      CHECK(run(last, stride));
      CHECK(actual == expected);
      CHECK(!run(last - 1, stride));
      CHECK(!run(last, w * bytes - 1));
      ++cases;
    }
  }
  CHECK(!texture_layout::Untile(src.data(), 16, src.data(), 8, 1, 1, 1, 3, 0, 0));
  std::printf("PASS: %zu layouts, padding, packed origins and truncated bounds\n", cases);
}

struct Buffer {
  inline static int alive = 0;
  inline static int mapped = 0;
  bool open = false;
  bool fail = false;
  std::vector<uint8_t> data;
  explicit Buffer(size_t bytes) : data(bytes) { ++alive; }
  ~Buffer() {
    CHECK(!open);
    --alive;
  }
  uint8_t* map() {
    CHECK(!open);
    if (fail)
      return nullptr;
    open = true;
    ++mapped;
    return data.data();
  }
  void unmap() {
    CHECK(open);
    open = false;
    --mapped;
  }
};

void TestPages() {
  using Arena = TextureUploadArena<Buffer>;
  Arena a, b;
  auto create = [](uint64_t bytes) { return std::make_unique<Buffer>(size_t(bytes)); };
  auto first = a.Allocate(513, true, create);
  auto second = a.Allocate(128, true, create);
  CHECK(first.offset == 0 && second.offset == 1024 && first.buffer == second.buffer);
  std::memset(first.data, 13, 513);
  second.data[0] = 59;
  auto large = a.Allocate(Arena::kPageBytes + 1, true, create);
  CHECK(large.dedicated && large.offset == 0);
  large.Finish();
  CHECK(Buffer::mapped == 1);
  auto other = b.Allocate(1, true, create);
  CHECK(other.buffer != first.buffer);
  a.Seal();
  auto more = a.Allocate(24, true, create);
  CHECK(more.buffer != first.buffer && more.buffer != other.buffer);
  CHECK(first.data[512] == 13 && second.data[0] == 59);
  a.Seal();
  b.Seal();
  CHECK(Buffer::mapped == 0);
  b.Retire();
  CHECK(b.Allocate(1, true, create).buffer == other.buffer);
  CHECK(first.data[512] == 13);
  a.Retire();
  CHECK(a.Allocate(Arena::kPageBytes, true, create).buffer == first.buffer);
  for (size_t i = 0; i < Arena::kCachedPages + 2; ++i)
    CHECK(a.Allocate(Arena::kPageBytes, true, create).data);
  b.Clear();
  a.Retire();
  CHECK(size_t(Buffer::alive) == Arena::kCachedPages);
  a.Clear();
  auto single = a.Allocate(256, false, create);
  CHECK(single.dedicated);
  single.Finish();
  auto fallback = a.Allocate(16, true, [&](uint64_t size) {
    return size == Arena::kPageBytes ? nullptr : create(size);
  });
  CHECK(fallback.dedicated);
  fallback.Finish();
  auto map_failure = a.Allocate(32, true, [&](uint64_t size) {
    auto out = create(size);
    out->fail = size == Arena::kPageBytes;
    return out;
  });
  CHECK(map_failure.dedicated);
  map_failure.Finish();
  CHECK(!a.Allocate(1, false, [](uint64_t) { return std::unique_ptr<Buffer>{}; }).data);
  CHECK(!a.Allocate(0, true, create).data);
  a.Clear();
  CHECK(Buffer::alive == 0 && Buffer::mapped == 0);
  std::puts("PASS: slot ownership, sealing, alignment, cache limit and allocation failure");
}

int calls = 0;
ScopedPresentPacer::Clock::time_point Count(bool timed) {
  ++calls;
  ScopedPresentPacer::BeforeSwap();  // no re-entry
  return timed ? ScopedPresentPacer::Clock::time_point{std::chrono::seconds(1)}
               : ScopedPresentPacer::Clock::time_point{};
}

void TestAssetCopy() {
  using namespace asset_copy;
  Chunk file{0x82466C38, 0xE1000000, 131072, 131075};
  for (uint8_t flags : {1, 2, 3, 4, 255})
    CHECK(file.Bytes(flags) == 0);
  CHECK(file.Bytes(0) == file.available);
  file.Advance(file.Bytes(0));
  CHECK(file.source == 0x82486C38 && file.destination == 0xE1020000);
  CHECK(file.available == 0 && file.remaining == 3 && !file.Bytes(0));
  file.available = 32;
  CHECK(file.Bytes(0) == 3);
  file.Advance(file.Bytes(0));
  CHECK(file.available == 29 && !file.remaining && !file.Bytes(0));
  file.remaining = 32;
  file.source = 0x82FFFFF0;
  CHECK(!file.Bytes(0));
  file.source = 0x82466C38;
  file.destination = 0xFFFFFFF0;
  CHECK(!file.Bytes(0));
  file.destination = 0xE0001000;
  file.available = 131073;
  CHECK(!file.Bytes(0));
  file.available = 32;
  file.remaining = 0xFFFFFFFF;
  CHECK(!file.Bytes(0));
  const uint32_t src = 0xEB969E88, dst = 0x40100030;
  CHECK(CanSwap16(dst, src, 0x20001, 2, 230400));
  CHECK(!CanSwap16(src, src, 0x20001, 2, 4));
  CHECK(!CanSwap16(dst, src + 8, 0x20001, 2, 32));
  CHECK(!CanSwap16(dst, src, 0x20001, 4, 32));
  CHECK(!CanSwap16(dst, src, 0x40001, 2, 32));
  CHECK(!CanSwap16(dst, src, 0x20001, 2, 0x80000010));
  CHECK(!CanSwap16(dst, 0xFFFFFFF8, 0x20001, 2, 40));
  CHECK(!CanSwap16(dst, src, 0x20001, 2, 0));
  std::vector<uint8_t> input(2 * 65536);
  for (uint32_t i = 0; i < 65536; ++i) {
    input[2 * i] = uint8_t(i >> 8);
    input[2 * i + 1] = uint8_t(i);
  }
  for (uint32_t count : {1u, 7u, 16u, 67u, 65536u}) {
    std::vector<uint8_t> swapped(count * 2 + 4, 0xCD);
    Swap16(swapped.data() + 2, input.data(), count);
    for (uint32_t i = 0; i < 2 * count; ++i)
      CHECK(swapped[2 + i] == input[i ^ 1]);
    CHECK(swapped[1] == 0xCD && swapped[2 + count * 2] == 0xCD);
  }
  std::puts("PASS: stored chunk cursors, compression fallback, alias rejection, all 65536 words");
}

void TestChannelExpansion() {
  constexpr uint32_t width = 257;
  std::array<uint8_t, width * 2> input{};
  std::array<uint8_t, width * 4 + 2> out{};
  for (uint32_t i = 0; i < input.size(); ++i)
    input[i] = uint8_t((i * 61u) ^ (i >> 1));
  for (uint32_t swizzle = 0; swizzle < 4096; ++swizzle) {
    out.fill(0xDD);
    texture_layout::TwoChannelExpansion(swizzle).WriteRow(input.data(), out.data() + 1, width);
    CHECK(out.front() == 0xDD && out.back() == 0xDD);
    for (uint32_t x = 0; x < width; ++x) {
      const uint8_t channels[8] = {input[2 * x], input[2 * x + 1], 0, 255, 0, 255, 0, 0};
      for (uint32_t c = 0; c < 4; ++c)
        CHECK(out[1 + 4 * x + c] == channels[(swizzle >> (3 * c)) & 7u]);
    }
  }
  std::puts("PASS: all 4096 two-channel swizzles, unaligned output and row boundaries");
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
  TestGuestPages();
#endif
  TestLayout();
  TestAssetCopy();
  TestChannelExpansion();
  TestPages();
  TestRecipes();
  TestPacing();
}
