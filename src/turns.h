#ifndef FEATUREHUB_SRC_TURNS_H_
#define FEATUREHUB_SRC_TURNS_H_

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "src/thread_util.h"

namespace featurehub::internal {

// A source that is sent the context has one at a time, so whoever needs another
// one waits for its turn. Contexts have them in the order they were asked for,
// and everyone who asks for the same one shares its turn: one request, and one
// wait, which begins when the turn does. But the last one the application sets
// has the last turn.
//
// A turn ends once everyone in it has left. It also ends, for those still in
// it, if a listener changes the context as the turn tells of its change, or if
// it takes too long. They must check, with the repository's generation, that
// what they read is still their own context's.
class ContextTurns {
 public:
  using Clock = std::chrono::steady_clock;

  class Turn {
   private:
    friend class ContextTurns;
    explicit Turn(std::string c) : context(std::move(c)) {}
    const std::string context;
    int users = 0;
    int telling = 0;       // how many of them are telling listeners
    bool started = false;
    bool held = false;     // its features are, so there is nothing to wait for
    bool failed = false;   // the wait is over, without them
    bool ended = false;
    Clock::time_point deadline;    // of the wait
    Clock::time_point busy_until;  // when everyone should have left
  };

  explicit ContextTurns(Clock::duration wait) : wait_(wait) {}

  // Someone's place in a turn, until it is destroyed.
  class Place {
   public:
    Place() = default;
    Place(ContextTurns* turns, std::shared_ptr<Turn> turn)
        : turns_(turns), turn_(std::move(turn)) {}
    Place(Place&& other) noexcept
        : turns_(other.turns_), turn_(std::move(other.turn_)) {}
    Place& operator=(Place&&) = delete;
    ~Place() {
      if (turn_ != nullptr) turns_->Leave(*turn_);
    }

    // False if no turn came.
    explicit operator bool() const { return turn_ != nullptr; }

    // When the wait for the context's features ends.
    Clock::time_point deadline() const {
      const std::lock_guard<std::mutex> lock(turns_->mutex_);
      return turn_->deadline;
    }
    bool ended() const {
      const std::lock_guard<std::mutex> lock(turns_->mutex_);
      return turn_->ended;
    }

    // Calls `change`, which makes the context the source's, unless the turn has
    // ended. It must not call the application.
    template <typename Change>
    bool IfCurrent(Change change) const {
      const std::lock_guard<std::mutex> lock(turns_->mutex_);
      if (turn_->ended) return false;
      change();
      return true;
    }

    // How the wait went. Features that are held can still be refreshed, which
    // may take until `busy_until`.
    void Held(Clock::time_point busy_until) const {
      const std::lock_guard<std::mutex> lock(turns_->mutex_);
      turn_->held = true;
      turn_->busy_until = std::max(turn_->busy_until, busy_until);
    }
    void Failed() const {
      const std::lock_guard<std::mutex> lock(turns_->mutex_);
      turn_->failed = true;
    }

    // Tells listeners of the change. One may change the context again at once:
    // it does not wait for this turn, which waits for it.
    template <typename Tell>
    void Telling(Tell tell) const {
      Count(1);
      const Turn* const before = std::exchange(telling_, turn_.get());
      tell();
      telling_ = before;
      Count(-1);
    }

   private:
    void Count(int change) const {
      const std::lock_guard<std::mutex> lock(turns_->mutex_);
      turn_->telling += change;
    }
    ContextTurns* turns_ = nullptr;
    std::shared_ptr<Turn> turn_;
  };

  // Waits for `context`'s turn, though not beyond `until`. `sets` is whether
  // the application is changing the context, rather than reading a flag.
  Place Enter(const std::string& context, bool sets,
              std::optional<Clock::time_point> until) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (closed_) return {};
    const std::shared_ptr<Turn> turn = Join(context, sets);
    ++turn->users;
    while (!turn->started) {
      const Clock::time_point now = Clock::now();
      if (closed_ || (until && now >= *until)) {
        LeaveLocked(*turn);
        return {};
      }
      const Clock::time_point stuck =
          turns_.front()->busy_until + kListenerPatience;
      if (now >= stuck) {  // a listener may even be waiting for this
        EndFirst();
        continue;
      }
      changed_.wait_until(lock, until ? std::min(stuck, *until) : stuck);
    }
    return Place(this, turn);
  }

  // No more turns come.
  void Close() {
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      closed_ = true;
    }
    changed_.notify_all();
  }

 private:
  // These are called with the lock held.
  std::shared_ptr<Turn> Join(const std::string& context, bool sets) {
    // The current one's listeners are changing it again.
    const bool replaces =
        !turns_.empty() && (turns_.front().get() == telling_ ||
                            (sets && turns_.front()->telling > 0));
    for (const auto& turn : turns_) {
      if (turn->context == context && CanBeJoined(*turn) &&
          (replaces || !sets || turn == turns_.back())) {
        return turn;
      }
      if (replaces) break;  // the others wait for the current one
    }
    auto turn = std::shared_ptr<Turn>(new Turn(context));
    if (replaces) {
      turns_.front()->ended = true;
      turns_.front() = turn;
    } else {
      turns_.push_back(turn);
    }
    StartFirst();
    return turn;
  }
  // Features that are held can be read for ever, so not if another context's
  // turn is waiting.
  bool CanBeJoined(const Turn& turn) const {
    if (!turn.started) return true;
    if (turn.failed) return false;
    return turn.held ? turns_.size() == 1 : Clock::now() < turn.deadline;
  }
  void StartFirst() {
    if (turns_.empty() || turns_.front()->started) return;
    Turn& turn = *turns_.front();
    turn.started = true;
    turn.deadline = turn.busy_until = Clock::now() + wait_;
    changed_.notify_all();
  }
  void EndFirst() {
    turns_.front()->ended = true;
    turns_.pop_front();
    StartFirst();
  }
  void LeaveLocked(Turn& turn) {
    if (--turn.users > 0 || turn.ended) return;
    turn.ended = true;
    turns_.erase(std::find_if(
        turns_.begin(), turns_.end(),
        [&turn](const auto& other) { return other.get() == &turn; }));
    StartFirst();
  }

  void Leave(Turn& turn) {
    const std::lock_guard<std::mutex> lock(mutex_);
    LeaveLocked(turn);
  }

  // The turn whose change this thread is telling listeners of.
  static inline thread_local const Turn* telling_ = nullptr;

  const Clock::duration wait_;
  std::mutex mutex_;
  std::condition_variable changed_;
  std::deque<std::shared_ptr<Turn>> turns_;  // the first is the current one
  bool closed_ = false;
};

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_TURNS_H_
