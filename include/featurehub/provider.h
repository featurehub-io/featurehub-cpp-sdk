#ifndef FEATUREHUB_PROVIDER_H_
#define FEATUREHUB_PROVIDER_H_

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "featurehub/interceptor.h"
#include "featurehub/logger.h"
#include "featurehub/repository.h"
#include "featurehub/store.h"
#include "featurehub/transport.h"
#include "openfeature/error_code.h"
#include "openfeature/provider.h"

namespace featurehub {

// A provider's configuration. A setting that is not given is read from the
// environment, with the names every server-side FeatureHub SDK uses (see the
// README), and then has the default given here.
struct ProviderOptions {
  // FeatureHub Edge's URL (FEATUREHUB_EDGE_URL).
  std::string edge_url;
  // An API key (FEATUREHUB_CLIENT_API_KEY, or else FEATUREHUB_SERVER_API_KEY).
  // With a client-evaluated key, one containing a '*', every flag is evaluated
  // here for its own context: a server that handles many users needs one. A
  // server-evaluated key is for one user, one provider and one context, never
  // more: another user's context, going by the targeting key, is refused with
  // INVALID_CONTEXT, even once the provider has been shut down and registered
  // again. One without a targeting key is an anonymous user's.
  std::string api_key;

  // Streaming, unless there is a poll interval (FEATUREHUB_CONNECT_TYPE).
  std::optional<ConnectMode> mode;
  // Required to poll: at least 5 seconds, or 0 to poll once and stop
  // (FEATUREHUB_CONNECT_INTERVAL).
  std::optional<std::chrono::milliseconds> poll_interval;

  // How long initialisation waits for the first features, and a resolution
  // for the features of a new context (with a server-evaluated key) or for a
  // passive refresh. One context's features are fetched at a time, each with a
  // wait of its own, so a resolution can take longer if another's come first.
  std::chrono::milliseconds wait_for_ready = std::chrono::seconds(10);

  // Sent with every request to FeatureHub.
  std::map<std::string, std::string> headers;

  // How long a poll may take: 8 seconds (FEATUREHUB_POLLING_REQ_TIMEOUT). 0 is
  // no limit.
  std::optional<std::chrono::milliseconds> request_timeout;
  // How long opening a stream may take: 30 seconds
  // (FEATUREHUB_SSE_CONNECT_TIMEOUT).
  std::optional<std::chrono::milliseconds> connect_timeout;
  // How long an open stream may be silent before it is reconnected: 6 minutes
  // (FEATUREHUB_SSE_READ_TIMEOUT). A healthy stream can be silent for 5.
  std::optional<std::chrono::milliseconds> read_timeout;
  ReconnectPolicy reconnect_policy;

  // A proxy's URL, as libcurl's CURLOPT_PROXY. libcurl's own environment
  // variables (https_proxy, ...) also work.
  std::string proxy;
  // Called with the CURL* easy handle of each request before it is made, to
  // set options the SDK does not have (a client certificate, say).
  // With CURLOPT_VERBOSE or CURLOPT_DEBUGFUNCTION, libcurl writes out the whole
  // request, with the API key.
  std::function<void(void* curl_easy_handle)> configure_curl;

  // Asked in order; the first that matches supplies the value.
  std::vector<std::shared_ptr<ValueInterceptor>> interceptors;
  std::vector<std::shared_ptr<FeatureStore>> stores;

  // Gets features from a shared store (Redis or Memcache) alone, without
  // connecting to FeatureHub or writing to the store. Another process has to
  // keep the store up to date. It needs a client-evaluated api_key, which names
  // the environment and is sent nowhere; edge_url and the settings of the
  // connection are ignored.
  bool read_only = false;

  // Replaces the connection to FeatureHub with another source of features.
  TransportFactory transport_factory;
  // For a transport_factory without an api_key: the source evaluates the
  // features, and is sent the context.
  bool send_context = false;

  LogHandler log;
};

enum class ProviderEventType {
  kReady,
  // Initialisation failed: not ready in time, or the only request failed with a
  // poll interval of 0 (kGeneral; kReady follows if the features do arrive), or
  // rejected (kProviderFatal).
  kError,
  // The connection has stopped for good. Flags still resolve, from the last
  // features.
  kStale,
  // Features were added, removed or changed.
  kConfigurationChanged,
};

struct ProviderEvent {
  ProviderEventType type;
  std::vector<std::string> flags_changed;  // kConfigurationChanged
  std::optional<openfeature::ErrorCode> error_code;  // kError
  std::string message;
};

// The FeatureHub OpenFeature provider:
//
//   auto provider = featurehub::FeatureHubProvider::Create(options);
//   if (!provider.ok()) { ... }
//   auto& api = openfeature::OpenFeatureAPI::GetInstance();
//   api.SetProviderAndWait(*provider);
//   api.GetClient()->GetBooleanValue("new-checkout", false, context);
//
// All methods can be called from any thread. A process that forks has to create
// and register its provider after it does: the threads that keep the features
// up to date do not survive a fork.
class FeatureHubProvider : public openfeature::FeatureProvider {
 public:
  using EventListener = std::function<void(const ProviderEvent&)>;

  // Reads the environment and checks the configuration. Nothing connects
  // until the provider is registered with OpenFeature.
  static absl::StatusOr<std::shared_ptr<FeatureHubProvider>> Create(
      ProviderOptions options = {});

  ~FeatureHubProvider() override;

  openfeature::Metadata GetMetadata() const override;

  // Called by OpenFeature. Connects, and waits for the first features.
  absl::Status Init(const openfeature::EvaluationContext& ctx) override;
  absl::Status Shutdown() override;

  absl::StatusOr<std::unique_ptr<openfeature::BoolResolutionDetails>>
  GetBooleanEvaluation(std::string_view flag, bool default_value,
                       const openfeature::EvaluationContext& ctx) override;
  absl::StatusOr<std::unique_ptr<openfeature::StringResolutionDetails>>
  GetStringEvaluation(std::string_view flag, std::string_view default_value,
                      const openfeature::EvaluationContext& ctx) override;
  absl::StatusOr<std::unique_ptr<openfeature::IntResolutionDetails>>
  GetIntegerEvaluation(std::string_view flag, int64_t default_value,
                       const openfeature::EvaluationContext& ctx) override;
  absl::StatusOr<std::unique_ptr<openfeature::DoubleResolutionDetails>>
  GetDoubleEvaluation(std::string_view flag, double default_value,
                      const openfeature::EvaluationContext& ctx) override;
  absl::StatusOr<std::unique_ptr<openfeature::ObjectResolutionDetails>>
  GetObjectEvaluation(std::string_view flag, openfeature::Value default_value,
                      const openfeature::EvaluationContext& ctx) override;

  // OpenFeature's C++ SDK does not have provider events yet, so the provider
  // offers its own. Listeners are called one at a time, in order, on the
  // SDK's threads: they should return quickly. With a server-evaluated key, one
  // must not wait for a flag to be resolved for another context: that may be
  // waiting for the listener. Once removed, one is not called again, and it can
  // remove itself.
  int AddEventListener(EventListener listener);
  void RemoveEventListener(int id);

  // Whether flags can be resolved: the first features have arrived. Unlike
  // OpenFeature's provider status, which its C++ SDK sets once, when the
  // provider is registered, this becomes true if they arrive late.
  bool IsReady() const;

  // The connection has stopped for good: see ConnectionEvent.
  bool connection_failed() const;
  bool environment_stale() const;
  int AddConnectionEventListener(
      FeatureRepository::ConnectionEventListener listener);
  void RemoveConnectionEventListener(int id);

  // For when the attributes of a server-evaluated key's one user change:
  // fetches the context's features, if they are not held, and waits for them.
  // Resolving a flag does this too; this one also asks again if an earlier
  // request for the same context failed. Another user is refused, with
  // InvalidArgument: shut this provider down, and create a new one. Does nothing
  // with a client-evaluated key.
  absl::Status SetContext(const openfeature::EvaluationContext& ctx);

 private:
  class Core;
  explicit FeatureHubProvider(std::shared_ptr<Core> core);
  std::shared_ptr<Core> core_;
};

}  // namespace featurehub

#endif  // FEATUREHUB_PROVIDER_H_
