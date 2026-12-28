#pragma once

#ifdef _WIN32
#include <windows.h>

#include <chrono>
#include <functional>
#include <semaphore>
#include <system_error>
#include <thread>
#include <utility>

namespace eternalsonata {

// Single producer, one outstanding flip. The producer may record guest
// commands for the next slot but must drain before touching the swap chain
// again, including before resize, a change in VSync, or shutdown.
class TimedPresent {
 public:
  using Clock = std::chrono::steady_clock;
  using Flip = std::function<bool()>;

  TimedPresent() = default;
  TimedPresent(const TimedPresent&) = delete;
  TimedPresent& operator=(const TimedPresent&) = delete;
  ~TimedPresent() { Stop(); }

  bool Schedule(Clock::time_point when, Flip flip) {
    if (pending_ || !flip)
      return false;
    if (!thread_.joinable()) {
      if (failed_)
        return false;
      timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                      SYNCHRONIZE | TIMER_MODIFY_STATE);
      if (!timer_) {
        failed_ = true;
        return false;
      }
      try {
        thread_ = std::thread([this] { Run(); });
      } catch (const std::system_error&) {
        CloseHandle(timer_);
        timer_ = nullptr;
        failed_ = true;
        return false;
      }
    }
    deadline_ = when;
    flip_ = std::move(flip);
    pending_ = true;
    start_.release();
    return true;
  }

  bool Drain() {
    if (!pending_)
      return true;
    done_.acquire();
    pending_ = false;
    flip_ = {};
    return success_;
  }

  void Stop() {
    if (!thread_.joinable())
      return;
    Drain();
    start_.release();  // Empty callback terminates the worker.
    thread_.join();
    CloseHandle(timer_);
    timer_ = nullptr;
  }

 private:
  void WaitUntilDeadline() {
    using namespace std::chrono;
    const auto remaining = deadline_ - Clock::now() - microseconds(650);
    if (remaining > microseconds(1)) {
      LARGE_INTEGER due{};
      due.QuadPart = -(duration_cast<nanoseconds>(remaining).count() / 100);
      if (!SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE) ||
          WaitForSingleObject(timer_, 30) != WAIT_OBJECT_0)
        return;  // A timer failure must not prevent the flip.
    }
    while (Clock::now() < deadline_)
      YieldProcessor();
  }

  void Run() {
    for (;;) {
      start_.acquire();
      if (!flip_)
        return;
      WaitUntilDeadline();
      success_ = flip_();
      done_.release();
    }
  }

  HANDLE timer_ = nullptr;
  std::thread thread_;
  std::binary_semaphore start_{0}, done_{0};
  Clock::time_point deadline_{};
  Flip flip_;
  bool pending_ = false;
  bool failed_ = false;
  bool success_ = true;
};

}  // namespace eternalsonata
#endif
