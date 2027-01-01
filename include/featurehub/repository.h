#ifndef FEATUREHUB_REPOSITORY_H_
#define FEATUREHUB_REPOSITORY_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace featurehub {

enum class Readiness {
  kNotReady,  // no features are held
  kReady,     // features are held and are current
  kStale,     // there are features to use, but they may not be current
  kFailed,    // the connection failed before any features arrived; final
};

// The connection has stopped for good and the features will not be updated.
enum class ConnectionEvent {
  kConnectionFailed,   // rejected, or gave up
  kEnvironmentStale,   // FeatureHub says the environment is stale
};

enum class FeatureSource { kFeatureHub, kStore };

enum class NotifyResult {
  kApplied,
  kInvalid,     // not the JSON a notification of that kind carries
  kSuperseded,  // for a context that is no longer the current one; ignored
};

// The evaluation context a source is to fetch features for. Empty (header "",
// sha "0") if strategies are evaluated locally.
struct SourceContext {
  uint64_t generation = 0;  // changes with every context change
  std::map<std::string, std::vector<std::string>> attributes;
  std::string header;  // the x-featurehub header's value, or ""
  std::string sha;     // the contextSha query parameter
};

// The features a provider resolves flags from. Transports and stores fill it
// through its methods that return a NotifyResult, which can be called from any
// thread.
//
// Their `generation` argument is the SourceContext::generation of the request
// or connection that a notification comes from. A transport that is sent the
// context should always give it: anything that arrives once the context has
// changed is then ignored, a failure included. Without it, a notification is
// taken to be for the current context, even if it was fetched before the change.
// Leave it out if the source is not sent the context.
class FeatureRepository {
 public:
  using ReadinessListener = std::function<void(Readiness)>;
  using ConnectionEventListener = std::function<void(ConnectionEvent)>;
  using FeaturesChangedListener =
      std::function<void(const std::vector<std::string>& keys)>;

  FeatureRepository();
  ~FeatureRepository();
  FeatureRepository(const FeatureRepository&) = delete;
  FeatureRepository& operator=(const FeatureRepository&) = delete;

  // A full set of features: a JSON array. Features that are not in it are
  // removed.
  NotifyResult NotifyFeatures(
      const nlohmann::json& features,
      FeatureSource source = FeatureSource::kFeatureHub,
      std::optional<uint64_t> generation = std::nullopt);
  // One feature added or changed.
  NotifyResult NotifyFeature(const nlohmann::json& feature,
                             std::optional<uint64_t> generation = std::nullopt);
  // One feature deleted. Its key or id is enough.
  NotifyResult NotifyDeleteFeature(
      const nlohmann::json& feature,
      std::optional<uint64_t> generation = std::nullopt);
  // The connection was lost and is being re-established. Changes nothing.
  NotifyResult NotifyBye(std::optional<uint64_t> generation = std::nullopt);
  // The connection has failed for good; nothing more will be sent.
  NotifyResult NotifyFailure(std::string message,
                             std::optional<uint64_t> generation = std::nullopt);
  // The environment is stale: after its last features, nothing more is sent.
  NotifyResult MarkEnvironmentStale(
      std::optional<uint64_t> generation = std::nullopt);

  Readiness readiness() const;
  bool connection_failed() const;
  bool environment_stale() const;
  std::string failure_message() const;

  // The context to fetch features for now.
  SourceContext CurrentContext() const;

  // Listeners are called one at a time, in the order things happened, on the
  // thread that caused them. A readiness that has changed again before a
  // listener's turn comes is not told to it, so one can be told kStale without
  // ever being told kReady. kStale means there are features to use: code that
  // waits for the first ones has to go on for it as well as for kReady. A
  // connection event listener added after an event is told of it at once.
  int AddReadinessListener(ReadinessListener listener);
  int AddConnectionEventListener(ConnectionEventListener listener);
  int AddFeaturesChangedListener(FeaturesChangedListener listener);
  void RemoveListener(int id);

  class Impl;  // used by the SDK itself
  Impl& impl() { return *impl_; }

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace featurehub

#endif  // FEATUREHUB_REPOSITORY_H_
