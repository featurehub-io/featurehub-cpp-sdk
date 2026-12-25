#include "src/config.h"

#include <gtest/gtest.h>

#include <cstdlib>

#include "src/http.h"

namespace featurehub::internal {
namespace {

using std::chrono::milliseconds;
using namespace std::chrono_literals;

constexpr char kClientKey[] = "default/isaan/ling*orm";
constexpr char kServerKey[] = "default/isaan/lingorm";

ProviderOptions Options(std::string key = kClientKey) {
  ProviderOptions options;
  options.edge_url = "https://edge.omu.co";
  options.api_key = std::move(key);
  options.log = [](LogLevel, std::string_view) {};
  return options;
}

void SetEnvironment(const char* name, const char* value) {
  ::setenv(name, value, 1);
}

TEST(Config, Durations) {
  EXPECT_EQ(ParseDuration("0"), 0ms);
  EXPECT_EQ(ParseDuration("0s"), 0ms);
  EXPECT_EQ(ParseDuration("30s"), 30s);
  EXPECT_EQ(ParseDuration("500ms"), 500ms);
  EXPECT_EQ(ParseDuration("1.5m"), 90s);
  EXPECT_EQ(ParseDuration("1h"), 1h);
  EXPECT_EQ(ParseDuration("0.1ms"), 1ms);  // not "poll once"
  for (const char* const text : {"30", "1.5", "1m30s", "-30s", "+30s", "30 s",
                                 "30S", "1us", ".5s", "5.s", "ten", "", "s"}) {
    EXPECT_FALSE(ParseDuration(text)) << text;
  }
}

TEST(Config, StreamsByDefault) {
  for (const char* const key : {kClientKey, kServerKey}) {
    const auto config = ResolveConfig(Options(key));
    ASSERT_TRUE(config.ok());
    EXPECT_EQ(config->target.mode, ConnectMode::kStreaming);
    EXPECT_EQ(config->client_evaluated, key == kClientKey);
    EXPECT_EQ(config->target.sends_context, key == kServerKey);
    EXPECT_GT(config->target.read_timeout, 5min);
  }
}

TEST(Config, ModeFromTheEnvironment) {
  struct Case {
    const char* type;
    const char* interval;
    std::optional<ConnectMode> mode;  // none is an error
    milliseconds poll_interval;
  };
  for (const Case& c : std::vector<Case>{
           {"active", "30s", ConnectMode::kActivePolling, 30s},
           {" PASSIVE ", " 5000ms ", ConnectMode::kPassivePolling, 5s},
           {"", "1.5m", ConnectMode::kActivePolling, 90s},
           {"", "0", ConnectMode::kActivePolling, 0s},
           {"streaming", "30s", ConnectMode::kStreaming, 0s},
           {" ", "", ConnectMode::kStreaming, 0s},
           {"active", "", std::nullopt, 0s},
           {"passive", "", std::nullopt, 0s},
           {"keep-silent", "30s", std::nullopt, 0s},
           {"", "30", std::nullopt, 0s},
           {"", "3s", std::nullopt, 0s},
           {"active", "500ms", std::nullopt, 0s},
           {"active", "-30s", std::nullopt, 0s},
       }) {
    SetEnvironment("FEATUREHUB_CONNECT_TYPE", c.type);
    SetEnvironment("FEATUREHUB_CONNECT_INTERVAL", c.interval);
    const auto config = ResolveConfig(Options());
    ASSERT_EQ(config.ok(), c.mode.has_value()) << c.type << " " << c.interval;
    if (!config.ok()) continue;
    EXPECT_EQ(config->target.mode, *c.mode);
    EXPECT_EQ(config->target.poll_interval, c.poll_interval);
  }
}

TEST(Config, CodeWinsOverTheEnvironment) {
  SetEnvironment("FEATUREHUB_CONNECT_TYPE", "keep-silent");
  SetEnvironment("FEATUREHUB_CONNECT_INTERVAL", "20s");
  SetEnvironment("FEATUREHUB_SSE_MAX_RETRY_DELAY", "1m");
  ProviderOptions options = Options();
  options.mode = ConnectMode::kPassivePolling;
  auto config = ResolveConfig(options);
  ASSERT_TRUE(config.ok());
  EXPECT_EQ(config->target.poll_interval, 20s);
  EXPECT_EQ(config->target.reconnect_policy.max_delay, 1min);
  options.poll_interval = 7s;
  options.reconnect_policy.max_delay = 10s;
  config = ResolveConfig(options);
  ASSERT_TRUE(config.ok());
  EXPECT_EQ(config->target.poll_interval, 7s);
  EXPECT_EQ(config->target.reconnect_policy.max_delay, 10s);
}

TEST(Config, PollIntervals) {
  ProviderOptions options = Options();
  options.mode = ConnectMode::kActivePolling;
  EXPECT_FALSE(ResolveConfig(options).ok());  // none
  for (const milliseconds interval : {-1ms, 1ms, 4000ms}) {
    options.poll_interval = interval;
    EXPECT_FALSE(ResolveConfig(options).ok()) << interval.count();
  }
  for (const milliseconds interval : {0ms, 5000ms}) {
    options.poll_interval = interval;
    EXPECT_TRUE(ResolveConfig(options).ok()) << interval.count();
  }
}

TEST(Config, TestPolling) {
  for (const char* const off : {"", "false", "yes"}) {
    SetEnvironment("FEATUREHUB_TEST_POLLING", off);
    ProviderOptions options = Options();
    options.poll_interval = 500ms;
    EXPECT_FALSE(ResolveConfig(options).ok()) << off;
  }
  SetEnvironment("FEATUREHUB_TEST_POLLING", " True ");
  SetEnvironment("FEATUREHUB_CONNECT_INTERVAL", "500ms");
  auto config = ResolveConfig(Options());
  ASSERT_TRUE(config.ok());
  EXPECT_EQ(config->target.poll_interval, 500ms);
  ProviderOptions options = Options();
  options.poll_interval = -500ms;
  EXPECT_FALSE(ResolveConfig(options).ok());
}

TEST(Config, OtherSettingsFromTheEnvironment) {
  SetEnvironment("FEATUREHUB_EDGE_URL", "https://edge.omu.co");
  SetEnvironment("FEATUREHUB_SERVER_API_KEY", kServerKey);
  SetEnvironment("FEATUREHUB_POLLING_REQ_TIMEOUT", "2s");
  SetEnvironment("FEATUREHUB_SSE_CONNECT_TIMEOUT", "3s");
  SetEnvironment("FEATUREHUB_SSE_READ_TIMEOUT", "10m");
  SetEnvironment("FEATUREHUB_SSE_INITIAL_RETRY_DELAY", "4s");
  SetEnvironment("FEATUREHUB_SSE_BACKOFF_MULTIPLIER", "1.5");
  auto config = ResolveConfig({});
  ASSERT_TRUE(config.ok());
  EXPECT_EQ(config->target.edge_url, "https://edge.omu.co");
  EXPECT_EQ(config->target.api_key, kServerKey);
  EXPECT_EQ(config->target.request_timeout, 2s);
  EXPECT_EQ(config->target.connect_timeout, 3s);
  EXPECT_EQ(config->target.read_timeout, 10min);
  EXPECT_EQ(config->target.reconnect_policy.network_delay, 4s);
  EXPECT_EQ(config->target.reconnect_policy.multiplier, 1.5);

  SetEnvironment("FEATUREHUB_CLIENT_API_KEY", kClientKey);
  for (const char* const bad : {"0.5", "2x", "-1"}) {
    SetEnvironment("FEATUREHUB_SSE_BACKOFF_MULTIPLIER", bad);
    config = ResolveConfig({});
    ASSERT_TRUE(config.ok());
    EXPECT_EQ(config->target.api_key, kClientKey);
    EXPECT_EQ(config->target.reconnect_policy.multiplier, 2) << bad;
  }
}

TEST(Config, RefusesWhatCannotWork) {
  EXPECT_FALSE(ResolveConfig({}).ok());
  ProviderOptions options = Options();
  options.api_key.clear();
  EXPECT_FALSE(ResolveConfig(options).ok());
  options = Options();
  options.edge_url.clear();
  EXPECT_FALSE(ResolveConfig(options).ok());
  options.edge_url = "edge.omu.co";
  EXPECT_FALSE(ResolveConfig(options).ok());
  options = Options();
  options.headers["x-kwong"] = "pastry\r\nx-evil: yes";
  EXPECT_FALSE(ResolveConfig(options).ok());
}

TEST(Http, EdgeUrls) {
  EXPECT_EQ(EdgeUrl("https://edge.omu.co/", "/features",
                    {{"apiKey", kClientKey}, {"contextSha", "0"}, {"sdk_version", "2"}}),
            "https://edge.omu.co/features?apiKey=default%2Fisaan%2Fling*orm&"
            "contextSha=0&sdk_version=2");
  EXPECT_EQ(EdgeUrl("https://omu.co/fh?tier=a&sdk_version=1&contextSha=x",
                    "/features/k", {{"contextSha", "0"}, {"sdk_version", "2"}}),
            "https://omu.co/fh/features/k?tier=a&contextSha=0&sdk_version=2");
  // A server called "features".
  EXPECT_EQ(EdgeUrl("http://features/", "/features", {}),
            "http://features/features");
  EXPECT_EQ(EdgeUrl("http://features/features//#kwong?a", "/features", {}),
            "http://features/features");
  // request_url.query_encode, which is not how a path is encoded.
  EXPECT_EQ(EdgeUrl("http://omu.co", "/features/o'm", {{"apiKey", "o'm"}}),
            "http://omu.co/features/o'm?apiKey=o%27m");
  // Escapes that are not.
  EXPECT_EQ(EdgeUrl("http://omu.co?api%4&%zz&api%4Bey=x&apiKey%", "/features", {}),
            "http://omu.co/features?api%254&%25zz&apiKey%25");
  // One that is, once a line break is removed.
  EXPECT_EQ(EdgeUrl("http://omu.co?q=%4\n1", "/features", {}),
            "http://omu.co/features?q=%41");
}

}  // namespace
}  // namespace featurehub::internal
