#ifndef FEATUREHUB_SRC_DISPATCHER_H_
#define FEATUREHUB_SRC_DISPATCHER_H_

#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#include "src/thread_util.h"

namespace featurehub::internal {

// Runs callbacks one at a time, in the order they were posted, and never with
// a lock held: post while holding the lock that orders them, then drain once
// it is released. If another thread is already draining, it runs them.
class Dispatcher {
 public:
  void Post(std::function<void()> callback) {
    const std::lock_guard<std::mutex> lock(mutex_);
    callbacks_.push_back(std::move(callback));
  }

  // Between these, Drain does nothing on this thread: it holds a lock that a
  // callback may need, or has not finished what one may wait for. Whoever ends
  // it drains, with no lock held.
  void Defer() {
    const std::lock_guard<std::mutex> lock(mutex_);
    ++deferring_[std::this_thread::get_id()];
  }
  void EndDefer() {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = deferring_.find(std::this_thread::get_id());
    if (--it->second == 0) deferring_.erase(it);
  }
  // Whether there are callbacks that nobody is running.
  bool HasWaiting() {
    const std::lock_guard<std::mutex> lock(mutex_);
    return !callbacks_.empty() && !draining_;
  }

  // on_error is called for a callback that throws; the others still run.
  void Drain(const std::function<void()>& on_error = nullptr) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (draining_ || deferring_.count(std::this_thread::get_id()) > 0) return;
    draining_ = true;
    while (!callbacks_.empty()) {
      const std::function<void()> callback = std::move(callbacks_.front());
      callbacks_.pop_front();
      lock.unlock();
      try {
        const WorkerThread::InListener in_listener;
        callback();
      } catch (...) {
        if (on_error) on_error();
      }
      lock.lock();
    }
    draining_ = false;
  }

 private:
  std::mutex mutex_;
  std::deque<std::function<void()>> callbacks_;
  bool draining_ = false;
  std::map<std::thread::id, int> deferring_;
};

// Listeners by id, in the order they were added. Not thread safe itself.
template <typename Listener>
using Listeners = std::map<int, Listener>;

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_DISPATCHER_H_
