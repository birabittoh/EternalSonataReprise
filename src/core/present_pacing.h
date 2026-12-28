#pragma once

#include <algorithm>
#include <chrono>
#include <utility>

namespace eternalsonata {

// Only a native swap made synchronously from the current guest present hook
// can claim this frame's target. Resizes and skipped swaps must not leave a
// deadline behind for a later frame or an overlay on a different thread.
class ScopedPresentTarget {
 public:
  using Time = std::chrono::steady_clock::time_point;

  explicit ScopedPresentTarget(Time target) : previous_(std::exchange(current_, target)) {}
  ~ScopedPresentTarget() { current_ = previous_; }
  ScopedPresentTarget(const ScopedPresentTarget&) = delete;
  ScopedPresentTarget& operator=(const ScopedPresentTarget&) = delete;

  static Time Take() { return std::exchange(current_, {}); }

 private:
  inline static thread_local Time current_{};
  Time previous_;
};

// How long after its start a frame is shown: long enough for the slowest recent
// frame, so a PC that finishes early does not pay for a hold it has no use for.
class PresentHold {
 public:
  using Duration = std::chrono::steady_clock::duration;

  // `ready` is how long the frame took to reach its present.
  void Note(Duration ready, Duration period) {
    hold_ = std::min(std::max(hold_ - kDecay, ready + kGpuMargin), period + kMaxOverrun);
  }
  Duration Get() const { return hold_; }
  void Reset() { hold_ = {}; }

 private:
  // Room for recording the present and for the GPU to finish.
  static constexpr Duration kGpuMargin = std::chrono::milliseconds(8);
  static constexpr Duration kMaxOverrun = std::chrono::milliseconds(4);
  // Per frame, slow enough that shortening the hold cannot be seen.
  static constexpr Duration kDecay = std::chrono::microseconds(20);
  Duration hold_{};
};

}  // namespace eternalsonata
