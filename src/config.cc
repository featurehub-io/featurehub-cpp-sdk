#include "src/config.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <utility>

#include "absl/status/status.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "src/limits.h"

namespace featurehub::internal {
namespace {

using std::chrono::milliseconds;

// Longer than any real setting, and short enough to add to a clock.
constexpr milliseconds kLongest = std::chrono::hours(24 * 365 * 10);

// The TypeScript SDK's.
constexpr std::string_view kNoEnvironment =
    "3ea0f571-c153-48bf-9543-df76c6f9ca50";

// digits, and optionally "." and more digits
size_t DecimalLength(std::string_view text) {
  const auto digits = [&text](size_t from) {
    size_t i = from;
    while (i < text.size() &&
           absl::ascii_isdigit(static_cast<unsigned char>(text[i]))) {
      ++i;
    }
    return i;
  };
  const size_t whole = digits(0);
  if (whole == 0 || whole >= text.size() || text[whole] != '.') return whole;
  const size_t fraction = digits(whole + 1);
  return fraction == whole + 1 ? 0 : fraction;
}

// A setting from the environment. An invalid one is logged, and not used.
std::optional<milliseconds> DurationSetting(const char* name,
                                            const LogHandler& log) {
  const std::string text = Environment(name);
  if (text.empty()) return std::nullopt;
  const auto duration = ParseDuration(text);
  if (!duration) {
    log(LogLevel::kWarning,
        absl::StrCat(name, " is not a duration such as 30s: \"", text,
                     "\". Using the default"));
  }
  return duration;
}

void SetDuration(std::optional<milliseconds>* setting, const char* name,
                 milliseconds otherwise, const LogHandler& log) {
  if (!*setting) *setting = DurationSetting(name, log);
  if (!*setting) *setting = otherwise;
  *setting = std::min(**setting, kLongest);
}

absl::Status CheckPositive(milliseconds value, std::string_view name) {
  return value.count() >= 0 ? absl::OkStatus()
                            : absl::InvalidArgumentError(absl::StrCat(
                                  name, " cannot be negative"));
}

// The mode and interval: from code, or else the environment.
absl::Status ResolveMode(Config* config) {
  ProviderOptions& options = config->options;
  std::optional<milliseconds> environment_interval;
  const auto read_interval = [&environment_interval]() -> absl::Status {
    const std::string text = Environment("FEATUREHUB_CONNECT_INTERVAL");
    if (text.empty()) return absl::OkStatus();
    environment_interval = ParseDuration(text);
    if (environment_interval) return absl::OkStatus();
    return absl::InvalidArgumentError(
        absl::StrCat("FEATUREHUB_CONNECT_INTERVAL must be a number and a unit "
                     "(ms, s, m or h), such as 30s, or 0: \"",
                     text, "\""));
  };

  if (!options.mode) {
    const std::string type =
        absl::AsciiStrToLower(Environment("FEATUREHUB_CONNECT_TYPE"));
    if (type == "active") {
      options.mode = ConnectMode::kActivePolling;
    } else if (type == "passive") {
      options.mode = ConnectMode::kPassivePolling;
    } else if (type == "streaming") {
      options.mode = ConnectMode::kStreaming;
    } else if (!type.empty()) {
      return absl::InvalidArgumentError(absl::StrCat(
          "FEATUREHUB_CONNECT_TYPE must be active, passive or streaming: \"",
          type, "\""));
    } else {
      if (!options.poll_interval) {
        if (absl::Status status = read_interval(); !status.ok()) return status;
      }
      options.mode = options.poll_interval || environment_interval
                         ? ConnectMode::kActivePolling
                         : ConnectMode::kStreaming;
    }
  }
  if (*options.mode == ConnectMode::kStreaming) {
    options.poll_interval.reset();
    return absl::OkStatus();
  }

  if (!options.poll_interval) {
    if (absl::Status status = read_interval(); !status.ok()) return status;
    options.poll_interval = environment_interval;
  }
  if (!options.poll_interval) {
    return absl::InvalidArgumentError(
        "polling needs an interval: set poll_interval, or "
        "FEATUREHUB_CONNECT_INTERVAL");
  }
  const milliseconds minimum(config->target.test_polling
                                 ? 1
                                 : Limits::Get().min_poll_interval_ms.load());
  if (options.poll_interval->count() < 0 ||
      (options.poll_interval->count() > 0 &&
       *options.poll_interval < minimum)) {
    return absl::InvalidArgumentError(absl::StrCat(
        "the poll interval must be at least ", minimum.count(),
        "ms, or 0 to poll once: ", options.poll_interval->count(), "ms"));
  }
  options.poll_interval = std::min(*options.poll_interval, kLongest);
  return absl::OkStatus();
}

// Nothing else supplies a read-only provider's features, so what a store would
// refuse and log is an error here.
absl::Status ResolveReadOnly(ProviderOptions* options) {
  options->edge_url.clear();
  if (options->api_key.empty()) {
    options->api_key = Environment("FEATUREHUB_CLIENT_API_KEY");
  }
  if (options->transport_factory != nullptr) {
    return absl::InvalidArgumentError(
        "a read_only provider has no connection: it cannot have a "
        "transport_factory");
  }
  if (!absl::StrContains(options->api_key, '*')) {
    return absl::InvalidArgumentError(
        "a read_only provider needs a client-evaluated API key: set api_key, "
        "or FEATUREHUB_CLIENT_API_KEY");
  }
  const std::string environment = EnvironmentId(options->api_key);
  if (environment.empty() || environment == kNoEnvironment) {
    return absl::InvalidArgumentError(
        "a read_only provider needs an API key that names its environment");
  }
  auto& stores = options->stores;
  // Last, or another store's full set would remove its features.
  const auto shared =
      std::stable_partition(stores.begin(), stores.end(), [](const auto& store) {
        return store == nullptr || !store->shared();
      });
  if (std::distance(shared, stores.end()) != 1) {
    return absl::InvalidArgumentError(
        "a read_only provider needs one shared store, such as "
        "RedisFeatureStore or MemcacheFeatureStore");
  }
  return absl::OkStatus();
}

absl::Status ResolveReconnectPolicy(ReconnectPolicy* policy,
                                    const LogHandler& log) {
  SetDuration(&policy->network_delay, "FEATUREHUB_SSE_INITIAL_RETRY_DELAY",
              std::chrono::seconds(3), log);
  SetDuration(&policy->max_delay, "FEATUREHUB_SSE_MAX_RETRY_DELAY",
              std::chrono::minutes(5), log);
  if (!policy->multiplier) {
    policy->multiplier = 2;
    const std::string text = Environment("FEATUREHUB_SSE_BACKOFF_MULTIPLIER");
    if (!text.empty()) {
      double multiplier = 0;
      if (DecimalLength(text) == text.size() &&
          absl::SimpleAtod(text, &multiplier) && multiplier >= 1 &&
          std::isfinite(multiplier)) {
        policy->multiplier = multiplier;
      } else {
        log(LogLevel::kWarning,
            absl::StrCat("FEATUREHUB_SSE_BACKOFF_MULTIPLIER is not a number of "
                         "at least 1: \"",
                         text, "\". Using the default"));
      }
    }
  }
  if (!(*policy->multiplier >= 1) || !std::isfinite(*policy->multiplier)) {
    return absl::InvalidArgumentError(
        "the reconnect policy's multiplier must be at least 1");
  }
  if (!(policy->jitter >= 0 && policy->jitter <= 1)) {
    return absl::InvalidArgumentError(
        "the reconnect policy's jitter must be from 0 to 1");
  }
  if (policy->max_attempts && *policy->max_attempts < 1) {
    return absl::InvalidArgumentError(
        "the reconnect policy's max_attempts must be at least 1");
  }
  return absl::OkStatus();
}

// Whether a URL's host name or port has a % in it. It is most likely a mistyped
// password, and libcurl would decode it and look it up. An IPv6 address in
// brackets can have one.
bool HasEscapedHost(std::string_view url) {
  std::string_view host = url.substr(url.find("://") + 3);
  // libcurl takes three slashes for two, and others a backslash for one.
  host.remove_prefix(std::min(host.find_first_not_of("/\\"), host.size()));
  host = host.substr(0, host.find_first_of("/?#"));
  if (const size_t user = host.rfind('@'); user != std::string_view::npos) {
    host = host.substr(user + 1);
  }
  if (absl::StartsWith(host, "[")) {
    const size_t end = host.find(']');
    host = end == std::string_view::npos ? "" : host.substr(end);
  }
  return absl::StrContains(host, '%');
}

}  // namespace

std::string Environment(const char* name) {
  const char* const value = std::getenv(name);
  return value == nullptr ? ""
                          : std::string(absl::StripAsciiWhitespace(value));
}

std::optional<milliseconds> ParseDuration(std::string_view text) {
  if (text == "0") return milliseconds(0);
  const size_t length = DecimalLength(text);
  const std::string_view unit = text.substr(length);
  double scale = 0;
  if (unit == "ms") {
    scale = 1;
  } else if (unit == "s") {
    scale = 1000;
  } else if (unit == "m") {
    scale = 60 * 1000;
  } else if (unit == "h") {
    scale = 60 * 60 * 1000;
  }
  double number = 0;
  if (length == 0 || scale == 0 ||
      !absl::SimpleAtod(text.substr(0, length), &number)) {
    return std::nullopt;
  }
  // Rounded up, so that a fraction of a millisecond is not 0.
  return milliseconds(static_cast<int64_t>(std::min(
      std::ceil(number * scale), static_cast<double>(kLongest.count()))));
}

LogHandler DefaultLog() {
  return [](LogLevel level, std::string_view message) {
    if (level < LogLevel::kWarning) return;
    std::cerr << absl::StrCat(
        "FeatureHub ", level == LogLevel::kError ? "error" : "warning", ": ",
        message, "\n");
  };
}

std::string EnvironmentId(std::string_view api_key) {
  const std::vector<std::string_view> parts = absl::StrSplit(api_key, '/');
  if (parts.size() == 3) return std::string(parts[1]);
  if (parts.size() == 2) return std::string(parts[0]);
  return std::string(kNoEnvironment);
}

absl::Status CheckHeaders(const std::map<std::string, std::string>& headers) {
  for (const auto& [name, value] : headers) {
    const bool valid_name =
        !name.empty() && std::all_of(name.begin(), name.end(), [](char c) {
          return absl::ascii_isgraph(static_cast<unsigned char>(c)) && c != ':';
        });
    if (!valid_name || value.find_first_of(std::string_view("\r\n\0", 3)) !=
                           std::string::npos) {
      return absl::InvalidArgumentError(
          absl::StrCat("not a valid HTTP header: \"", name, "\""));
    }
  }
  return absl::OkStatus();
}

absl::Status ResolveEdge(std::string* edge_url, std::string* api_key) {
  if (edge_url->empty()) *edge_url = Environment("FEATUREHUB_EDGE_URL");
  if (api_key->empty()) *api_key = Environment("FEATUREHUB_CLIENT_API_KEY");
  if (api_key->empty()) *api_key = Environment("FEATUREHUB_SERVER_API_KEY");
  if (edge_url->empty() != api_key->empty()) {
    return absl::InvalidArgumentError(
        edge_url->empty()
            ? "an API key needs an Edge URL: set edge_url, or "
              "FEATUREHUB_EDGE_URL"
            : "an Edge URL needs an API key: set api_key, or "
              "FEATUREHUB_CLIENT_API_KEY or FEATUREHUB_SERVER_API_KEY");
  }
  if (!edge_url->empty() && !absl::StartsWithIgnoreCase(*edge_url, "http://") &&
      !absl::StartsWithIgnoreCase(*edge_url, "https://")) {
    return absl::InvalidArgumentError(
        "the Edge URL must start with http:// or https://");
  }
  if (!edge_url->empty() && HasEscapedHost(*edge_url)) {
    return absl::InvalidArgumentError("the Edge URL is not valid");
  }
  return absl::OkStatus();
}

absl::StatusOr<Config> ResolveConfig(ProviderOptions options) {
  Config config;
  config.options = std::move(options);
  ProviderOptions& resolved = config.options;
  if (!resolved.log) resolved.log = DefaultLog();
  const LogHandler& log = resolved.log;

  if (absl::Status status =
          resolved.read_only
              ? ResolveReadOnly(&resolved)
              : ResolveEdge(&resolved.edge_url, &resolved.api_key);
      !status.ok()) {
    return status;
  }
  if (absl::Status status = CheckHeaders(resolved.headers); !status.ok()) {
    return status;
  }
  const bool has_key = !resolved.api_key.empty() && !resolved.read_only;
  config.has_source = has_key || resolved.transport_factory != nullptr;
  if (!config.has_source && resolved.stores.empty()) {
    return absl::InvalidArgumentError(
        "nothing to get features from: set an Edge URL and API key, a store or "
        "a transport_factory");
  }
  config.client_evaluated =
      has_key ? absl::StrContains(resolved.api_key, '*')
              : resolved.transport_factory == nullptr || !resolved.send_context;
  config.server_evaluated_key = has_key && !config.client_evaluated;

  TransportTarget& target = config.target;
  target.test_polling =
      absl::EqualsIgnoreCase(Environment("FEATUREHUB_TEST_POLLING"), "true");
  if (target.test_polling) {
    log(LogLevel::kWarning,
        "test mode is on: there is no minimum poll interval");
  }
  if (resolved.transport_factory != nullptr) {
    // The transport decides for itself what these mean.
    if (!resolved.mode) resolved.mode = ConnectMode::kStreaming;
  } else if (config.has_source) {
    if (absl::Status status = ResolveMode(&config); !status.ok()) return status;
  }

  SetDuration(&resolved.request_timeout, "FEATUREHUB_POLLING_REQ_TIMEOUT",
              std::chrono::seconds(8), log);
  SetDuration(&resolved.connect_timeout, "FEATUREHUB_SSE_CONNECT_TIMEOUT",
              std::chrono::seconds(30), log);
  SetDuration(&resolved.read_timeout, "FEATUREHUB_SSE_READ_TIMEOUT",
              std::chrono::minutes(6), log);
  if (resolved.read_timeout->count() == 0) {
    resolved.read_timeout = std::chrono::minutes(6);
  }
  resolved.wait_for_ready = std::min(resolved.wait_for_ready, kLongest);
  for (const auto& [value, name] :
       std::initializer_list<std::pair<milliseconds, std::string_view>>{
           {resolved.wait_for_ready, "wait_for_ready"},
           {*resolved.request_timeout, "request_timeout"},
           {*resolved.connect_timeout, "connect_timeout"},
           {*resolved.read_timeout, "read_timeout"},
           {resolved.reconnect_policy.network_delay.value_or(milliseconds(0)),
            "network_delay"},
           {resolved.reconnect_policy.status_delay, "status_delay"},
           {resolved.reconnect_policy.max_delay.value_or(milliseconds(0)),
            "max_delay"}}) {
    if (absl::Status status = CheckPositive(value, name); !status.ok()) {
      return status;
    }
  }
  if (absl::Status status =
          ResolveReconnectPolicy(&resolved.reconnect_policy, log);
      !status.ok()) {
    return status;
  }
  if (has_key && resolved.mode == ConnectMode::kStreaming &&
      resolved.transport_factory == nullptr) {
    if (*resolved.read_timeout <= std::chrono::minutes(5)) {
      log(LogLevel::kWarning,
          "the streaming read timeout should be more than 5 minutes: "
          "FeatureHub can be silent for that long when nothing changes");
    }
    if (!Environment("FEATUREHUB_CONNECT_INTERVAL").empty()) {
      log(LogLevel::kWarning,
          "FEATUREHUB_CONNECT_INTERVAL is not used when streaming");
    }
  }

  target.edge_url = resolved.edge_url;
  target.api_key = resolved.api_key;
  target.mode = resolved.mode.value_or(ConnectMode::kStreaming);
  target.poll_interval = resolved.poll_interval.value_or(milliseconds(0));
  target.headers = resolved.headers;
  target.request_timeout = *resolved.request_timeout;
  target.connect_timeout = *resolved.connect_timeout;
  target.read_timeout = *resolved.read_timeout;
  target.reconnect_policy = resolved.reconnect_policy;
  target.proxy = resolved.proxy;
  target.configure_curl = resolved.configure_curl;
  target.sends_context = config.has_source && !config.client_evaluated;
  target.log = log;
  return config;
}

}  // namespace featurehub::internal
