#ifndef FEATUREHUB_SRC_DISPATCHER_H_
#define FEATUREHUB_SRC_DISPATCHER_H_

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <system_error>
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

  bool IsDeferred() {
    const std::lock_guard<std::mutex> lock(mutex_);
    return deferring_.count(std::this_thread::get_id()) > 0;
  }

  // on_error is called for a callback that throws; the others still run.
  void Drain(const std::function<void()>& on_error = nullptr) {
    if (Claim(false)) Run(on_error);
  }

  // The same for an application's callbacks. They are not called on a thread
  // that brings features, which would then bring none: they are given one of
  // their own. `owner` keeps this for as long as that runs.
  void DrainApplications(std::shared_ptr<void> owner,
                         std::function<void()> on_error) {
    if (!WorkerThread::IsCurrent()) return Drain(on_error);
    if (!Claim(true)) return;
    const auto run = [this, owner = std::move(owner),
                      on_error = std::move(on_error)] { Run(on_error); };
    try {
      std::thread(run).detach();
    } catch (const std::system_error&) {  // there can be no more threads
      run();
    }
  }

  // Waits for a thread made for the callbacks to finish them, though not for
  // long, as one may be waiting for the caller, or be the caller.
  void WaitForOwnThread(std::chrono::steady_clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (own_thread_ && runner_ == std::this_thread::get_id()) return;
    idle_.wait_until(lock, deadline, [this] { return !own_thread_; });
  }

 private:
  // Whether there is anything to do. If so, Run has to be called.
  bool Claim(bool own_thread) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (draining_ || callbacks_.empty() ||
        deferring_.count(std::this_thread::get_id()) > 0) {
      return false;
    }
    draining_ = true;
    own_thread_ = own_thread;
    runner_ = {};  // the last one's, until Run says which it is
    return true;
  }
  void Run(const std::function<void()>& on_error) {
    std::unique_lock<std::mutex> lock(mutex_);
    runner_ = std::this_thread::get_id();
    while (!callbacks_.empty()) {
      std::function<void()> callback = std::move(callbacks_.front());
      callbacks_.pop_front();
      lock.unlock();
      try {
        callback();
      } catch (...) {
        if (on_error) on_error();
      }
      // Without the lock: it may hold the last reference to a provider.
      callback = nullptr;
      lock.lock();
    }
    draining_ = false;
    own_thread_ = false;
    idle_.notify_all();
  }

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
