#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace rex::ui {

// Used only for an irreversible final application close. The callback must
// not need the locks held by the thread attempting shutdown.
class ExitWatch {
 public:
  ExitWatch(std::chrono::milliseconds timeout, std::function<void()> expired)
      : worker_([this, timeout, expired = std::move(expired)](std::stop_token stop) {
          std::unique_lock lock(mutex_);
          wake_.wait_for(lock, stop, timeout, [] { return false; });
          if (!stop.stop_requested()) {
            lock.unlock();
            expired();
          }
        }) {}

 private:
  std::mutex mutex_;
  std::condition_variable_any wake_;
  // Destroyed first: requests stop, wakes the wait and joins before the CV dies.
  std::jthread worker_;
};

}  // namespace rex::ui
