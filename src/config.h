#ifndef FEATUREHUB_SRC_CONFIG_H_
#define FEATUREHUB_SRC_CONFIG_H_

#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "absl/status/statusor.h"
#include "featurehub/provider.h"

namespace featurehub::internal {

// Checked options, with the environment's settings and the defaults filled in.
struct Config {
  ProviderOptions options;
  TransportTarget target;  // without its repository
  bool has_source = false;  // false if features only come from stores
  bool client_evaluated = true;
  // Its provider is for one user for good, even if it is started again.
  bool server_evaluated_key = false;
};

absl::StatusOr<Config> ResolveConfig(ProviderOptions options);

// An environment variable, trimmed. "" if it is not set.
std::string Environment(const char* name);

// A duration such as 30s, 500ms, 1.5m or 1h, or 0: the grammar every FeatureHub
// SDK shares. nullopt for anything else.
std::optional<std::chrono::milliseconds> ParseDuration(std::string_view text);

LogHandler DefaultLog();

// The environment an API key is for, or a placeholder if it does not say.
std::string EnvironmentId(std::string_view api_key);

// Fills in the URL and API key from the environment, and checks them.
absl::Status ResolveEdge(std::string* edge_url, std::string* api_key);
absl::Status CheckHeaders(const std::map<std::string, std::string>& headers);

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_CONFIG_H_
