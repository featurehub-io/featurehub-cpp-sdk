#ifndef FEATUREHUB_TRANSPORT_H_
#define FEATUREHUB_TRANSPORT_H_

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "featurehub/logger.h"
#include "featurehub/repository.h"

namespace featurehub {

enum class ConnectMode { kStreaming, kActivePolling, kPassivePolling };

// How a streaming connection reconnects. What is not set comes from the
// environment (see the README), or else has the default given here.
struct ReconnectPolicy {
  // After a network error, or the stream ending: 3 seconds. A server's SSE
  // "retry:" replaces it.
  std::optional<std::chrono::milliseconds> network_delay;
  // After an HTTP status that is retried (a 5xx, say).
  std::chrono::milliseconds status_delay = std::chrono::seconds(30);
  // How much the delay grows with each consecutive failure: 2.
  std::optional<double> multiplier;
  // The longest delay: 5 minutes.
  std::optional<std::chrono::milliseconds> max_delay;
  // Each delay is cut by a random amount of up to this share of it, so that
  // many clients do not reconnect at once.
  double jitter = 0.5;
  // Consecutive failures after which the connection stops for good.
  std::optional<int> max_attempts;
  // Which HTTP statuses are retried: by default, every one but a 4xx. One that
  // is not retried stops the connection for good.
  std::function<bool(int status)> should_retry_status;
};

// What a transport is given.
struct TransportTarget {
  std::shared_ptr<FeatureRepository> repository;
  std::string edge_url;  // "" if not configured
  std::string api_key;   // "" if not configured
  ConnectMode mode = ConnectMode::kStreaming;
  std::chrono::milliseconds poll_interval{0};
  std::map<std::string, std::string> headers;
  std::chrono::milliseconds request_timeout{0};  // 0 is no limit
  std::chrono::milliseconds connect_timeout{0};
  std::chrono::milliseconds read_timeout{0};
  ReconnectPolicy reconnect_policy;
  std::string proxy;
  std::function<void(void* curl_easy_handle)> configure_curl;
  bool sends_context = false;
  bool test_polling = false;
  LogHandler log;  // never empty
};

// Moves features from a source into the repository. The SDK has transports for
// FeatureHub; supply a TransportFactory to use another source. Notify the
// repository with FeatureSource::kFeatureHub, which is the default, and not
// kStore: a store's features are not the source's answer.
//
// No method may block, except RefreshIfStale for at most `max_wait`, and
// Close. In particular, ContextChanged must not wait for another thread that
// uses the provider: that one may be waiting for it.
class Transport {
 public:
  virtual ~Transport() = default;

  // Starts fetching. The first full set given to the repository makes the
  // provider ready.
  virtual void Start() = 0;

  // The features of repository.CurrentContext() are wanted: fetch them unless
  // this transport already has, or is doing so. Only called if the source is sent the
  // context.
  virtual void ContextChanged() {}

  // Called before each resolution when polling passively: fetch the features
  // if they are older than the poll interval, and wait for them.
  virtual void RefreshIfStale(std::chrono::milliseconds /*max_wait*/) {}

  // Stops, and releases connections. Listeners are called on the thread that
  // notifies the repository, and one may be waiting for this: do not wait for
  // such a thread without a limit. An exception is logged.
  virtual void Close() = 0;
};

using TransportFactory =
    std::function<std::unique_ptr<Transport>(const TransportTarget& target)>;

}  // namespace featurehub

#endif  // FEATUREHUB_TRANSPORT_H_
