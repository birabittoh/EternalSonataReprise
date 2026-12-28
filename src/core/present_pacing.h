#pragma once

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

}  // namespace eternalsonata
