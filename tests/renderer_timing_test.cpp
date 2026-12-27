// Standalone tests. No game data, generated guest code or GPU required.
#include "present_pacing.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "timed_present.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {
using namespace eternalsonata;

void Check(bool value, int line) {
  if (!value) {
    std::fprintf(stderr, "renderer timing test failed on line %d\n", line);
    std::abort();
  }
}
#define CHECK(x) Check(bool(x), __LINE__)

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

void TestTargets() {
  using Target = ScopedPresentTarget;
  using Time = Target::Time;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  CHECK(Target::Take() == Time{});
  {
    Target skipped(deadline);
  }
  CHECK(Target::Take() == Time{});
  {
    Target outer(deadline);
    {
      Target disabled(Time{});
      CHECK(Target::Take() == Time{});
    }
    std::thread other([] { CHECK(Target::Take() == Time{}); });
    other.join();
    CHECK(Target::Take() == deadline);
    CHECK(Target::Take() == Time{});
  }
  CHECK(Target::Take() == Time{});
  std::puts("PASS: disabled, skipped, nested, cross-thread and single-use targets");
}
}  // namespace

int main() {
#ifdef _WIN32
  TestTimedPresent();
#endif
  TestTargets();
}
