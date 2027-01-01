#ifndef FEATUREHUB_SRC_REPOSITORY_IMPL_H_
#define FEATUREHUB_SRC_REPOSITORY_IMPL_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "src/dispatcher.h"
#include "featurehub/interceptor.h"
#include "featurehub/logger.h"
#include "featurehub/repository.h"
#include "src/strategies.h"
#include "src/thread_util.h"

namespace featurehub {

// What a flag evaluates to, before OpenFeature's rules are applied.
struct Evaluation {
  std::shared_ptr<const FeatureState> feature;  // null if there is none
  nlohmann::json value;
  std::optional<std::string> strategy_id;
  bool split = false;
};

// One of FeatureHub's updates, as it arrived. They are numbered from 1.
struct RawUpdate {
  enum class Kind { kFeatures, kFeature, kDelete };
  Kind kind;
  nlohmann::json payload;
  uint64_t number;
};

class FeatureRepository::Impl
    : public std::enable_shared_from_this<FeatureRepository::Impl> {
 public:
  using Clock = std::chrono::steady_clock;
  using RawUpdateListener = std::function<void(const RawUpdate&)>;

  // Follows FeatureHub's updates, though not a store's. The listener is called
  // with the repository locked, so that none is missed or out of order: it
  // must only queue the update. Sets `number` to that of the last one before.
  int AddRawUpdateListener(RawUpdateListener listener, uint64_t* number);
  void RemoveRawUpdateListener(int id);

  // Applies a shared store's full set, unless FeatureHub has sent something
  // after update `number`: the stored features may be older. Returns whether
  // it was applied.
  bool NotifyStored(const nlohmann::json& features, uint64_t number);
  // Applies a read-only provider's store's full set. It is the only source, so
  // the versions held do not matter.
  void ReplaceWithStored(const nlohmann::json& features);

  // Of the features held.
  std::vector<std::pair<std::string, int64_t>> IdsAndVersions() const;

  void SetLog(LogHandler log);

  // The provider's own listeners, set before anything can change. An
  // application's listener that is blocked does not hold them up. They must
  // not call the application's: `drain` is called after them, to do that.
  struct ProviderListeners {
    ReadinessListener readiness;
    ConnectionEventListener connection;
    FeaturesChangedListener features;
    std::function<void()> drain;
  };
  void SetProviderListeners(ProviderListeners listeners) {
    provider_ = std::move(listeners);
  }

  void Log(LogLevel level, std::string_view message) const;

  // Replaces the context features are fetched for. Ready becomes Stale until
  // they arrive. Does nothing if it is the same one. Returns true if it
  // changed. Sets `generation` to the context's.
  bool ChangeContext(const internal::Attributes& attributes,
                     uint64_t* generation = nullptr);

  // Whether the features held are for the context with a generation.
  bool Holds(uint64_t generation) const;
  bool stopped() const;  // connection failed, or environment stale

  // Waits for features (for the current context), or for it to be known that
  // they will not come. Returns true if they are held. With a `generation`,
  // only that context's count: it ends if there is a newer one.
  bool WaitForFeatures(Clock::time_point deadline,
                       std::optional<uint64_t> generation = std::nullopt);
  // Ends every wait for good.
  void Close();
  // Once nothing brings features any more.
  void WaitForListeners(Clock::time_point deadline) {
    dispatcher_.WaitForOwnThread(deadline);
  }

  // How many of the source's polls have failed, and how many had when whoever
  // is asking for the current context began to. One that failed since then is
  // the answer: callers who wait for the same request share its failure.
  std::atomic<uint64_t> failed_polls{0};
  std::atomic<uint64_t> failed_polls_when_asked{0};
  // The newest of those who ask at once is the one that counts.
  void AskAgainAfter(uint64_t failed) {
    uint64_t before = failed_polls_when_asked;
    while (before < failed && !failed_polls_when_asked.compare_exchange_weak(
                                  before, failed)) {
    }
  }

  // How many are waiting for features now.
  std::atomic<int> waiting{0};
  // The only request for a context's features has failed, so waiting for them
  // is no use; and it is being made again after all.
  void GiveUp(uint64_t generation);
  void TryAgain();
  bool gave_up() const;
  // Whether the provider's source, FeatureHub or a read-only provider's shared
  // store, has ever given a full set.
  bool has_source_set() const;

  // Whether it has for the current context.
  bool HasSourceAnswered() const;

  // While one exists, listeners are not told anything on this thread. They are
  // told what has been put off when it is destroyed, or by Tell: no lock may be
  // held then, so make it before taking one.
  class Deferral {
   public:
    explicit Deferral(Impl& repository) : repository_(repository) {
      Defer();
    }
    ~Deferral() { EndDefer(); }
    Deferral(const Deferral&) = delete;
    Deferral& operator=(const Deferral&) = delete;
    bool HasWaiting() const {
      return repository_.provider_dispatcher_.HasWaiting() ||
             repository_.dispatcher_.HasWaiting();
    }
    void Tell() {
      EndDefer();
      Defer();
    }

   private:
    void Defer() {
      repository_.provider_dispatcher_.Defer();
      repository_.dispatcher_.Defer();
    }
    void EndDefer() {
      repository_.provider_dispatcher_.EndDefer();
      repository_.dispatcher_.EndDefer();
      repository_.Drain();
    }
    Impl& repository_;
  };

  // The feature with a key, null if there is none. False if the features held
  // are not those of the context with `generation`, where one is given.
  bool Find(std::string_view key, std::optional<uint64_t> generation,
            std::shared_ptr<const FeatureState>* feature) const;
  static Evaluation Evaluate(
      std::shared_ptr<const FeatureState> feature,
      const internal::Attributes& context,
      const std::vector<std::shared_ptr<ValueInterceptor>>& interceptors);
  Evaluation Evaluate(
      std::string_view key, const internal::Attributes& context,
      const std::vector<std::shared_ptr<ValueInterceptor>>& interceptors) const;

 private:
  friend class FeatureRepository;
  using Features =
      std::map<std::string, std::shared_ptr<const FeatureState>, std::less<>>;

  // These are called with the lock held.
  bool Superseded(std::optional<uint64_t> generation) const {
    return generation && *generation != context_.generation;
  }
  bool StoppedLocked() const { return connection_failed_ || environment_stale_; }
  enum class SetKind { kFeatureHub, kStore, kOnlySource };
  NotifyResult NotifySet(const nlohmann::json& features, SetKind kind,
                         std::optional<uint64_t> generation,
                         std::optional<uint64_t> after_update);
  bool GaveUpLocked() const {
    return given_up_generation_ == context_.generation;
  }
  // What a store's full set makes of the features held.
  Features MergeStored(std::map<std::string, FeatureState> incoming,
                       const std::vector<FeatureState>& stored) const;
  void PublishRaw(RawUpdate::Kind kind, const nlohmann::json& payload);
  void SetReadiness(Readiness readiness);
  // Nothing more will be fetched: if a change back to the context whose
  // features are held was in progress, they are the ones it was to fetch.
  void KeepHeldContext() {
    if (context_.header == held_header_) held_generation_ = context_.generation;
  }
  // Posts a call of an application's listener, unless it is removed by then.
  template <typename Listener, typename... Args>
  void PostTo(int id, const Listener& listener, Args... args) {
    dispatcher_.Post([this, id, listener = Listener(listener), args...] {
      if (IsListening(id)) listener(args...);
    });
  }
  bool IsListening(int id) const;
  void PostConnectionEvent(ConnectionEvent event);
  void PostFeaturesChanged(std::vector<std::string> keys);

  // Tells listeners what has been posted: the provider's own first.
  void Drain();

  mutable std::mutex mutex_;
  std::condition_variable changed_;
  Features features_;
  Readiness readiness_ = Readiness::kNotReady;
  uint64_t readiness_changes_ = 0;
  bool received_features_ = false;  // a full set, ever
  bool connection_failed_ = false;
  bool environment_stale_ = false;
  bool closed_ = false;
  std::string failure_message_;

  SourceContext context_{0, {}, "", "0"};
  // The context the features held were fetched for.
  std::string held_header_;
  uint64_t held_generation_ = 0;
  // The context of the last full set that was not a store's.
  std::optional<uint64_t> source_generation_;
  bool only_source_set_ = false;  // a read-only provider's
  std::optional<uint64_t> given_up_generation_;

  int next_listener_ = 1;
  internal::Listeners<ReadinessListener> readiness_listeners_;
  internal::Listeners<ConnectionEventListener> connection_listeners_;
  internal::Listeners<FeaturesChangedListener> features_listeners_;
  internal::Listeners<RawUpdateListener> raw_listeners_;
  uint64_t updates_ = 0;  // how many FeatureHub has sent
  ProviderListeners provider_;
  internal::Dispatcher provider_dispatcher_;  // for those
  internal::Dispatcher dispatcher_;           // for the application's
  LogHandler log_;
};

}  // namespace featurehub

#endif  // FEATUREHUB_SRC_REPOSITORY_IMPL_H_
