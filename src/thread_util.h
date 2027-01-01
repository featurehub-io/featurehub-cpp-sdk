#ifndef FEATUREHUB_SRC_THREAD_UTIL_H_
#define FEATUREHUB_SRC_THREAD_UTIL_H_

#include <chrono>
#include <functional>
#include <thread>
#include <utility>

namespace featurehub::internal {

// How long to wait for a listener that may itself be waiting for the caller.
constexpr std::chrono::seconds kListenerPatience{1};

// A thread that brings features. Everything it uses must be its own, as it can
// outlive this. Listeners are not called on it, as they may need it.
class WorkerThread {
 public:
  void Start(std::function<void()> run) {
    thread_ = std::thread([run = std::move(run)] {
      is_current_ = true;
      run();
    });
  }

  // Waits for the thread, which has been told to stop. A logger, say, may do
  // this on that very thread, which cannot wait for itself: it is left to
  // finish.
  void Stop() {
    if (!thread_.joinable()) return;
    if (thread_.get_id() == std::this_thread::get_id()) {
      thread_.detach();
    } else {
      thread_.join();
    }
  }

  // Whether the current thread is one.
  static bool IsCurrent() { return is_current_; }

 private:
  std::thread thread_;
  static inline thread_local bool is_current_ = false;
};

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_THREAD_UTIL_H_
