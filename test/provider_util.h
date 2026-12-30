#ifndef FEATUREHUB_TEST_PROVIDER_UTIL_H_
#define FEATUREHUB_TEST_PROVIDER_UTIL_H_

#include <gtest/gtest.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "featurehub/provider.h"
#include "openfeature/openfeature_api.h"
#include "src/limits.h"
#include "test/test_server.h"

namespace featurehub::testing {

using namespace std::chrono_literals;

constexpr char kClientKey[] = "default/isaan/ling*orm";
constexpr char kServerKey[] = "default/isaan/lingorm";

inline openfeature::EvaluationContext User(const std::string& name) {
  return openfeature::EvaluationContext::Builder().WithTargetingKey(name).Build();
}

// A server-evaluated key is for one user, always ling here. What
// changes is one of that user's own attributes.
inline openfeature::EvaluationContext Eating(const std::string& snack) {
  return openfeature::EvaluationContext::Builder()
      .WithTargetingKey("ling")
      .WithAttribute("snack", snack)
      .Build();
}

// The x-featurehub header for that.
inline std::string SnackHeader(const std::string& snack) {
  return "snack=" + snack + ",userkey=ling";
}

inline ProviderOptions OptionsFor(const TestServer& server,
                                  std::string key = kClientKey) {
  internal::Limits::Get().min_poll_interval_ms = 1;
  ProviderOptions options;
  options.edge_url = server.url();
  options.api_key = std::move(key);
  options.log = [](LogLevel, std::string_view) {};
  options.reconnect_policy.network_delay = 100ms;
  options.reconnect_policy.status_delay = 100ms;
  options.reconnect_policy.jitter = 0;
  return options;
}

inline ProviderOptions PollingOptions(
    const TestServer& server, std::chrono::milliseconds interval,
    std::string key = kClientKey,
    ConnectMode mode = ConnectMode::kActivePolling) {
  ProviderOptions options = OptionsFor(server, std::move(key));
  options.mode = mode;
  options.poll_interval = interval;
  return options;
}

inline std::shared_ptr<FeatureHubProvider> Make(ProviderOptions options) {
  auto provider = FeatureHubProvider::Create(std::move(options));
  EXPECT_TRUE(provider.ok()) << provider.status();
  return *provider;
}

inline std::string Read(FeatureHubProvider& provider, const std::string& flag,
                        const openfeature::EvaluationContext& context) {
  return (*provider.GetStringEvaluation(flag, "always wonder", context))
      ->GetValue();
}

// Records a provider's events, as text.
class EventLog {
 public:
  explicit EventLog(FeatureHubProvider& provider) {
    provider.AddEventListener([state = state_](const ProviderEvent& event) {
      std::string text;
      switch (event.type) {
        case ProviderEventType::kReady:
          text = "READY";
          break;
        case ProviderEventType::kError:
          text = "ERROR " + std::string(openfeature::ToString(*event.error_code));
          break;
        case ProviderEventType::kStale:
          text = "STALE";
          break;
        case ProviderEventType::kConfigurationChanged:
          text = "CHANGED";
          for (const std::string& key : event.flags_changed) text += " " + key;
          break;
      }
      const std::lock_guard<std::mutex> lock(state->mutex);
      state->events.push_back(text);
    });
  }
  std::vector<std::string> events() const {
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->events;
  }
  // The events, once there are `count`: a change can be seen a moment before
  // its event is.
  std::vector<std::string> AtLeast(size_t count) const {
    Eventually([this, count] { return events().size() >= count; });
    return events();
  }

 private:
  struct State {
    std::mutex mutex;
    std::vector<std::string> events;
  };
  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace featurehub::testing

#endif  // FEATUREHUB_TEST_PROVIDER_UTIL_H_
