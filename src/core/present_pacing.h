#pragma once

#include <chrono>
#include <utility>

namespace eternalsonata {

// The guest calls the renderer synchronously from its present hook. Allow a
// single native swap on this thread to consume the hook's wait. A skipped
// swap, another thread, a resize or an unsupported backend leaves it for the
// normal end-of-frame limiter. Overlay-only presents never call BeforeSwap.
class ScopedPresentPacer {
 public:
  using Clock = std::chrono::steady_clock;
  using Callback = Clock::time_point (*)(bool timed);

  explicit ScopedPresentPacer(Callback callback)
      : parent_(std::exchange(current_, this)), callback_(callback) {}
  ~ScopedPresentPacer() { current_ = parent_; }
  ScopedPresentPacer(const ScopedPresentPacer&) = delete;
  ScopedPresentPacer& operator=(const ScopedPresentPacer&) = delete;

  static bool Available() { return current_ && current_->callback_; }

  static Clock::duration BeforeSwap(Clock::time_point* target = nullptr) {
    auto* scope = current_;
    if (!Available())
      return {};
    const auto callback = std::exchange(scope->callback_, nullptr);
    scope->consumed_ = true;
    const auto start = Clock::now();
    const auto base = callback(target != nullptr);
    if (target)
      *target = base;
    scope->elapsed_ = Clock::now() - start;
    return scope->elapsed_;
  }

  bool consumed() const { return consumed_; }
  Clock::duration elapsed() const { return elapsed_; }

 private:
  inline static thread_local ScopedPresentPacer* current_ = nullptr;
  ScopedPresentPacer* parent_;
  Callback callback_;
  bool consumed_ = false;
  Clock::duration elapsed_{};
};

// Preserve fractional timer error on normal frames. After a missed fixed-60
// swap, leave a full interval before the next one. Paying back e.g. a 12 ms
// miss with a 4.7 ms frame produces a visible short/long pair on a VRR panel.
inline std::chrono::steady_clock::time_point NextFrameDeadline(
    std::chrono::steady_clock::time_point deadline, std::chrono::steady_clock::time_point after,
    std::chrono::steady_clock::duration period, bool pace_swap, bool timed = false) {
  // A timed flip can absorb small variations in the simulation thread's
  // wake time. Keep both clocks on the same grid, rebasing on a real miss.
  const auto tolerance = std::chrono::microseconds(timed ? 1250 : 250);
  if (deadline + period <= after || (pace_swap && after > deadline + tolerance))
    return after + period;
  return deadline + period;
}

}  // namespace eternalsonata
