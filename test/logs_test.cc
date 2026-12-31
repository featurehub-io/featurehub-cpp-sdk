#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "featurehub/feature_updater.h"
#include "test/provider_util.h"

// Nothing secret is logged, or in an error or event message
// (featurehub-protocol.yaml request_url.in_logs, conformance urls-in-logs).
namespace featurehub::testing {
namespace {

using nlohmann::json;

class LogsTest : public ::testing::Test {
 protected:
  // Libraries might write to these themselves.
  void SetUp() override {
    ::testing::internal::CaptureStdout();
    ::testing::internal::CaptureStderr();
  }
  void Add(std::string_view text) {
    const std::lock_guard<std::mutex> lock(mutex_);
    absl::StrAppend(&text_, text, "\n");
  }
  // Ignoring case, as libraries can write host names in lowercase.
  void ExpectNoSecrets() {
    Add(::testing::internal::GetCapturedStdout());
    Add(::testing::internal::GetCapturedStderr());
    const std::lock_guard<std::mutex> lock(mutex_);
    for (const char* const secret :
         {"pastry", "token", "ling-secret", "apiKey", "contextSha",
          "isaan-snack", "userkey", "http://"}) {
      EXPECT_FALSE(absl::StrContainsIgnoreCase(text_, secret))
          << secret << " is in: " << text_;
    }
  }
  // Runs a provider against a URL, and collects all that it says.
  void Run(const std::string& url, ConnectMode mode, const std::string& key,
           std::chrono::milliseconds wait) {
    ProviderOptions options;
    options.edge_url = url;
    options.api_key = key;
    options.mode = mode;
    if (mode != ConnectMode::kStreaming) options.poll_interval = 0ms;
    options.reconnect_policy.network_delay = 100ms;
    options.wait_for_ready = wait;
    options.log = [this](LogLevel, std::string_view message) { Add(message); };
    auto created = FeatureHubProvider::Create(options);
    if (!created.ok()) return Add(created.status().message());
    FeatureHubProvider& provider = **created;
    provider.AddEventListener(
        [this](const ProviderEvent& event) { Add(event.message); });
    const auto user = openfeature::EvaluationContext::Builder()
                          .WithTargetingKey("ling")
                          .WithAttribute("snack", "isaan-snack")
                          .Build();
    Add(provider.Init(user).message());
    const auto details = *provider.GetStringEvaluation("kwong", "d", user);
    Add(details->GetErrorMessage().value_or(""));
    EXPECT_TRUE(provider.Shutdown().ok());
  }
  void Update(const std::string& url) {
    FeatureUpdaterOptions options;
    options.edge_url = url;
    options.api_key = "default/isaan/ling-secret";
    const auto updater = FeatureUpdater::Create(options);
    if (!updater.ok()) return Add(updater.status().message());
    FeatureUpdate update;
    update.value = "tofu";
    Add(updater->Update("kwong", update).message);
  }

  std::mutex mutex_;
  std::string text_;
};

std::string Secret(const std::string& url) {
  return "http://ling:pastry-password@" + url.substr(7) + "/edge?token=1";
}

TEST_F(LogsTest, Requests) {
  for (const int status : {200, 204, 302, 403, 503}) {
    TestServer server([status](const Request& request, int, TestServer::Reply& r) {
      const std::string url = "http://" + request.Header("host") + request.target;
      r.Send(status, url, "Content-Type: " + url + "\r\nLocation: " + url + "\r\n");
    });
    for (const ConnectMode mode :
         {ConnectMode::kStreaming, ConnectMode::kActivePolling}) {
      Run(Secret(server.url()), mode, "default/isaan/ling-secret", 50ms);
    }
    Update(Secret(server.url()));
  }
  for (const std::string url :
       {"http://ling:pastry-password@127.0.0.1:1/?token=1",
        "http://ling:pastry-password@127.0.0.1:pastry-password/?token=1",
        "http://ling:pastry-password@[token/?token=1",
        "http://ling:pastry password@no such host/?token=1",
        "http://", "http://%zz/?token=1", "http://ling:pastry-password/?token=1",
        "http://ling:x@pastry-password@token.invalid/?token=1",
        "http://ling:1/pastry-password@token.invalid",
        "http://ling:1/pastry-password?kwong@token.invalid",
        "http://ling:1/pastry-password#kwong@token.invalid",
        "http://ling:1/pastry-password%40token.invalid"}) {
    for (const ConnectMode mode :
         {ConnectMode::kStreaming, ConnectMode::kPassivePolling}) {
      Run(url, mode, "default/isaan/ling-secret*orm", 200ms);
    }
    Update(url);
  }
  // Refused before any request, by a message that has "http://" in it.
  for (const char* const url :
       {"\x01http://pastry-password%61x/", " http://pastry-password%61x/",
        "isaan.example.com", "ling:pastry-password@isaan/?token=1",
        "ling:pastry-password/kwong", "ling:pastry-password",
        "ling://pastry-password/kwong", "//pastry-password/kwong",
        "http:/ling:pastry-password@isaan.example.com",
        "http:ling:pastry-password@isaan.example.com",
        "http:/\\pastry-password%61x/", "http:\\/pastry-password%61x/"}) {
    const char* const refused =
        "the Edge URL must start with http:// or https://";
    ProviderOptions options;
    options.edge_url = url;
    options.api_key = "default/isaan/ling-secret";
    options.log = [this](LogLevel, std::string_view message) { Add(message); };
    EXPECT_EQ(FeatureHubProvider::Create(options).status().message(), refused);
    FeatureUpdaterOptions updater;
    updater.edge_url = url;
    updater.api_key = options.api_key;
    EXPECT_EQ(FeatureUpdater::Create(updater).status().message(), refused);
  }
  // Nor is a host name with a % in it, which libcurl would decode and look up.
  for (const char* const url :
       {"http://pastry-password%40token.invalid/", "http://pastry-password%2Fx",
        "http://pastry-password%C3%A9/?token=1", "http://pastry-password%25x/",
        // libcurl takes these for two slashes.
        "http:///pastry-password%61x/", "https:///ling@pastry-password%C3%A9",
        "https://ling:chago@pastry-password%61:80#token",
        "http://\\pastry-password%61x/", "http://\\/pastry-password%61x/",
        "http:///\\/pastry-password%61x/",
        "http://ling:pastry-password%40token"}) {
    const char* const refused = "the Edge URL is not valid";
    ProviderOptions options;
    options.edge_url = url;
    options.api_key = "default/isaan/ling-secret";
    options.log = [this](LogLevel, std::string_view message) { Add(message); };
    EXPECT_EQ(FeatureHubProvider::Create(options).status().message(), refused);
    FeatureUpdaterOptions updater;
    updater.edge_url = url;
    updater.api_key = options.api_key;
    EXPECT_EQ(FeatureUpdater::Create(updater).status().message(), refused);
  }
  // It can be anywhere else.
  for (const char* const url :
       {"http://ling%40kwong:always%2Fwonder@isaan.example.com",
        "http://isaan.example.com/tofu%20", "http://isaan.example.com?a=%40",
        "http://[fe80::1%25en0]:80/"}) {
    ProviderOptions options;
    options.edge_url = url;
    options.api_key = "default/isaan/ling-secret";
    EXPECT_TRUE(FeatureHubProvider::Create(options).ok()) << url;
  }
  ExpectNoSecrets();
}

// An answer that repeats the request's URL.
TEST_F(LogsTest, DamagedAnswers) {
  const auto feature = [](const char* field, const char* missing,
                          const std::string& url) {
    json damaged = Feature("1", "kwong", 1, "STRING", "pastry");
    damaged[field] = url;
    damaged.erase(missing);
    return json::array({damaged});
  };
  std::vector<std::function<std::string(const std::string&)>> bodies = {
      [](const std::string& url) { return url; },
      [](const std::string& url) { return json::array({url}).dump(); },
      [](const std::string& url) { return Body(url); }};
  for (const char* const field : {"id", "key", "version", "type", "value", "l"}) {
    for (const char* const missing : {"none", "id", "version", "type", "value"}) {
      if (std::string_view(missing) != "none" && std::string_view(field) != "key") {
        continue;
      }
      bodies.emplace_back([=](const std::string& url) {
        return Body(feature(field, missing, url));
      });
      bodies.emplace_back([=](const std::string& url) {
        return feature(field, missing, url).dump();
      });
    }
  }
  for (const auto& body : bodies) {
    for (const bool streaming : {true, false}) {
      TestServer server([&](const Request& request, int, TestServer::Reply& r) {
        const std::string text =
            body("http://" + request.Header("host") + request.target);
        if (!streaming) return r.Send(200, text);
        r.Stream();
        for (const char* const name : {"features", "feature", "delete_feature",
                                       "config", "ack", "failure"}) {
          r.Event(name, text);
        }
      });
      Run(Secret(server.url()),
          streaming ? ConnectMode::kStreaming : ConnectMode::kActivePolling,
          "default/isaan/ling-secret", 30ms);
    }
  }
  ExpectNoSecrets();
}

}  // namespace
}  // namespace featurehub::testing
