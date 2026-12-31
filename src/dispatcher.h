#ifndef FEATUREHUB_SRC_DISPATCHER_H_
#define FEATUREHUB_SRC_DISPATCHER_H_

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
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
    if (Claim(false)) Run(on_error);
  }

  // The same in two steps, for a thread made for it: Claim says whether there
  // is anything to do, and Run then has to be called.
  bool Claim(bool own_thread) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (draining_ || callbacks_.empty() ||
        deferring_.count(std::this_thread::get_id()) > 0) {
      return false;
    }
    draining_ = true;
    own_thread_ = own_thread;
    return true;
  }
  void Run(const std::function<void()>& on_error) {
    std::unique_lock<std::mutex> lock(mutex_);
    runner_ = std::this_thread::get_id();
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
    own_thread_ = false;
    idle_.notify_all();
  }

  // Waits for a thread made for the callbacks to finish them, though not for
  // long, as one may be waiting for the caller, or be the caller.
  void WaitForOwnThread(std::chrono::milliseconds patience) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (own_thread_ && runner_ == std::this_thread::get_id()) return;
    idle_.wait_for(lock, patience, [this] { return !own_thread_; });
  }

 private:
  std::mutex mutex_;
  std::deque<std::function<void()>> callbacks_;
  std::condition_variable idle_;
  bool draining_ = false;
  bool own_thread_ = false;  // draining, on a thread made for it
  std::thread::id runner_;
  std::map<std::thread::id, int> deferring_;
};

// Listeners by id, in the order they were added. Not thread safe itself.
template <typename Listener>
using Listeners = std::map<int, Listener>;

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_DISPATCHER_H_
