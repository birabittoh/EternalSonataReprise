// Standalone tests. No game data, generated guest code or GPU required.
#include "present_pacing.h"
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
  TestPacing();
}
