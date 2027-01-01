#include <curl/curl.h>
#include <gtest/gtest.h>

#include <fstream>

#include "featurehub/feature_updater.h"
#include "test/provider_util.h"
#include "test/test_server.h"

// featurehub-protocol.yaml featurehub_edge.request_url: the bytes a server
// receives, as an HTTP library can rewrite a URL.
namespace featurehub::testing {
namespace {

using nlohmann::json;

// The URL a request was for, as the server received it.
std::string UrlOf(const Request& request) {
  return "http://" + request.Header("host") + request.target;
}

// The server has no certificate.
std::string Http(const json& url) {
  const std::string text = url.get<std::string>();
  return text.rfind("https:", 0) == 0 ? "http:" + text.substr(6) : text;
}

// Answers polls, streams and updates alike.
void Answer(const Request& request, int, TestServer::Reply& r) {
  if (request.Header("accept") == "text/event-stream") {
    r.Stream();
    r.Event("features", "[]");
    r.Hang();
  } else {
    r.Send(200, request.method == "PUT" ? "" : Body(json::array()));
  }
}

struct Requests {
  Request poll;
  Request stream;
  Request update;
};

Requests Send(const TestServer& server, const std::string& edge_url,
              const std::string& api_key, const std::string& feature_key,
              const openfeature::EvaluationContext& context) {
  Requests result;
  // Whatever the URL's server and port are, connects to the test's.
  const std::string to = "::" + server.url().substr(std::string("http://").size());
  const std::unique_ptr<curl_slist, void (*)(curl_slist*)> connect_to(
      curl_slist_append(nullptr, to.c_str()), curl_slist_free_all);
  std::function<void(void*)> configure_curl;
  if (edge_url.rfind(server.url(), 0) != 0) {
    configure_curl = [&connect_to](void* curl) {
      curl_easy_setopt(static_cast<CURL*>(curl), CURLOPT_CONNECT_TO,
                       connect_to.get());
    };
  }
  ProviderOptions options = PollingOptions(server, 0ms, api_key);
  options.edge_url = edge_url;
  options.configure_curl = configure_curl;
  EXPECT_TRUE(Make(options)->Init(context).ok());
  result.poll = server.requests().back();

  options = OptionsFor(server, api_key);
  options.mode = ConnectMode::kStreaming;
  options.edge_url = edge_url;
  options.configure_curl = configure_curl;
  EXPECT_TRUE(Make(options)->Init(context).ok());
  result.stream = server.requests().back();

  FeatureUpdaterOptions updater;
  updater.edge_url = edge_url;
  updater.api_key = api_key;
  updater.configure_curl = configure_curl;
  EXPECT_TRUE(
      FeatureUpdater::Create(updater)->Update(feature_key, {json(true)}).success());
  result.update = server.requests().back();
  return result;
}

// A copy of featurehub-sdk-docs specs/fixtures/request_urls.json. Its snapshot
// and browser_stream URLs are for SDKs that have those.
TEST(RequestUrls, Fixture) {
  std::ifstream file(FEATUREHUB_FIXTURES "/request_urls.json");
  const json fixture = json::parse(file);
  TestServer server(Answer);
  int checked = 0;
  for (const json& entry : fixture["edge"]) {
    if (entry["api_keys"].size() > 1) continue;  // this SDK takes one key
    ++checked;
    SCOPED_TRACE(entry["name"].get<std::string>());
    openfeature::EvaluationContext::Builder context;
    for (const auto& [name, values] : entry["context"].items()) {
      if (name == "userkey") {
        context.WithTargetingKey(values.at(0).get<std::string>());
      } else {
        context.WithAttribute(name, values.get<std::vector<std::string>>());
      }
    }
    const Requests sent =
        Send(server, Http(entry["host"]), entry["api_keys"][0],
             entry["feature_key"], context.Build());
    EXPECT_EQ(UrlOf(sent.poll), Http(entry["poll"]));
    EXPECT_EQ(UrlOf(sent.stream), Http(entry["stream"]));
    EXPECT_EQ(UrlOf(sent.update), Http(entry["update"]));
    const json& header = entry["x_featurehub"];
    for (const Request& request : {sent.poll, sent.stream}) {
      EXPECT_EQ(request.Has("x-featurehub"), !header.is_null());
      if (!header.is_null()) EXPECT_EQ(request.Header("x-featurehub"), header);
    }
    EXPECT_FALSE(sent.update.Has("x-featurehub"));
  }
  EXPECT_EQ(checked, 34);
}

// request_url.sent_as_built, for the path: libcurl removes "." and ".." parts.
TEST(RequestUrls, ThePathIsSentAsItIs) {
  TestServer server(Answer);
  // Newer versions of libcurl make a path's escapes uppercase.
  const std::string path = "/omu%7e/./isaan/../a%7eb%7E%2d";
  const Requests sent =
      Send(server, server.url() + path, kClientKey, "..", User("orm"));
  EXPECT_EQ(sent.poll.target,
            path + "/features?apiKey=default%2Fisaan%2Fling*orm&contextSha=0&"
                   "sdk_version=2");
  EXPECT_EQ(sent.stream.target,
            path + "/features/default/isaan/ling*orm?contextSha=0&sdk_version=2");
  EXPECT_EQ(sent.update.target, path + "/features/default/isaan/ling*orm/..");
}

// An HTTP proxy is asked for the whole URL, not for a path it cannot place.
TEST(RequestUrls, AProxyIsSentTheWholeUrl) {
  TestServer proxy(Answer);
  const std::string base = "http://edge.example.com/omu%7e";
  FeatureUpdaterOptions options;
  options.edge_url = base;
  options.api_key = kClientKey;
  options.proxy = proxy.url();
  EXPECT_TRUE(
      FeatureUpdater::Create(options)->Update("kwong", {json(true)}).success());
  options.proxy.clear();
  ::setenv("http_proxy", proxy.url().c_str(), 1);
  EXPECT_TRUE(
      FeatureUpdater::Create(options)->Update("kwong", {json(true)}).success());
  ::unsetenv("http_proxy");
  const auto requests = proxy.requests();
  ASSERT_EQ(requests.size(), 2);
  for (const auto& request : requests) {
    EXPECT_EQ(request.target.rfind("http://edge.example.com/omu%7", 0), 0)
        << request.target;
  }
}

}  // namespace
}  // namespace featurehub::testing
