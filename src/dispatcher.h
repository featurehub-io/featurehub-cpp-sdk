#ifndef FEATUREHUB_SRC_DISPATCHER_H_
#define FEATUREHUB_SRC_DISPATCHER_H_

#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <utility>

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

  // on_error is called for a callback that throws; the others still run.
  void Drain(const std::function<void()>& on_error = nullptr) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (draining_) return;
    draining_ = true;
    while (!callbacks_.empty()) {
      const std::function<void()> callback = std::move(callbacks_.front());
      callbacks_.pop_front();
      lock.unlock();
      try {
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
};

// Listeners by id, in the order they were added. Not thread safe itself.
template <typename Listener>
using Listeners = std::map<int, Listener>;

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_DISPATCHER_H_
