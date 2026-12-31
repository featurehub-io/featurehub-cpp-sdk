#ifndef FEATUREHUB_SRC_THREAD_UTIL_H_
#define FEATUREHUB_SRC_THREAD_UTIL_H_

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace featurehub::internal {

// How long to wait for a listener that may itself be waiting for the caller.
constexpr std::chrono::seconds kListenerPatience{1};

// A thread that calls listeners. Everything it uses must be its own, as it can
// outlive this.
class WorkerThread {
  struct State {
    std::mutex mutex;
    std::condition_variable changed;
    bool finished = false;
    int listeners = 0;  // being called, one from within another
  };

 public:
  void Start(std::function<void()> run) {
    state_ = std::make_shared<State>();
    thread_ = std::thread([state = state_, run = std::move(run)] {
      current_ = state.get();
      run();
      current_ = nullptr;
      const std::lock_guard<std::mutex> lock(state->mutex);
      state->finished = true;
      state->changed.notify_all();
    });
  }

  // Waits for the thread, which has been told to stop. A listener may be doing
  // this on that very thread, or be waiting for the one that is: then the
  // thread is left to finish.
  void Stop() {
    if (!thread_.joinable()) return;
    if (thread_.get_id() == std::this_thread::get_id()) return thread_.detach();
    std::unique_lock<std::mutex> lock(state_->mutex);
    State& state = *state_;
    while (true) {
      state.changed.wait(
          lock, [&] { return state.finished || state.listeners > 0; });
      if (state.finished) break;
      if (!state.changed.wait_for(lock, kListenerPatience, [&] {
            return state.finished || state.listeners == 0;
          })) {
        return thread_.detach();
      }
    }
    lock.unlock();
    thread_.join();
  }

  // Exists while the current thread calls a listener.
  class InListener {
   public:
    InListener() : state_(current_) { Add(1); }
    ~InListener() { Add(-1); }
    InListener(const InListener&) = delete;
    InListener& operator=(const InListener&) = delete;

   private:
    void Add(int change) {
      if (state_ == nullptr) return;
      const std::lock_guard<std::mutex> lock(state_->mutex);
      state_->listeners += change;
      state_->changed.notify_all();
    }
    State* const state_;
  };

 private:
  std::shared_ptr<State> state_;
  std::thread thread_;
  // The current thread's, if it is one of these.
  static inline thread_local State* current_ = nullptr;
};

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_THREAD_UTIL_H_
