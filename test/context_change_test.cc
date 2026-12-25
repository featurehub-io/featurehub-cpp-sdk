#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <curl/curl.h>

#include <thread>

#include "src/config.h"
#include "src/context.h"
#include "src/polling_transport.h"
#include "src/repository_impl.h"
#include "src/streaming_transport.h"
#include "test/provider_util.h"
#include "test/test_server.h"

// featurehub-protocol.yaml providers.context_change.requests, for each way of
// connecting.
namespace featurehub::testing {
namespace {

using ::testing::HasSubstr;
using ::testing::Values;
using nlohmann::json;
using Reply = TestServer::Reply;

class ContextChangeTest : public ::testing::TestWithParam<ConnectMode> {
 protected:
  static bool Streaming() { return GetParam() == ConnectMode::kStreaming; }

  static ProviderOptions Options(const TestServer& server) {
    return Streaming() ? OptionsFor(server, kServerKey)
                       : PollingOptions(server, 0ms, kServerKey, GetParam());
  }

  static internal::Attributes Attributes(const std::string& snack) {
    return *internal::MapEvaluationContext(Eating(snack));
  }

  static std::unique_ptr<Transport> MakeTransport(
      const TestServer& server, std::shared_ptr<FeatureRepository> repository) {
    TransportTarget target = internal::ResolveConfig(Options(server))->target;
    target.repository = std::move(repository);
    if (Streaming()) return std::make_unique<internal::StreamingTransport>(target);
    return std::make_unique<internal::PollingTransport>(target);
  }

  // The feature "who", whose value is the context it was asked for with.
  static void SendWho(const Request& request, Reply& r) {
    const json features = json::array(
        {Feature("1", "who", 1, "STRING", request.Header("x-featurehub"))});
    if (!Streaming()) return r.Send(200, Body(features));
    r.Stream();
    r.Event("features", features.dump());
    r.Hang();
  }
};

// Conformance context-and-sha-match. The provider finishes one change before it
// starts the next, unless it runs out of time, so this changes them itself.
TEST_P(ContextChangeTest, TheHeaderAndShaAreOneContexts) {
  TestServer server([](const Request& request, int n, Reply& r) {
    r.Wait(milliseconds(n % 3 * 5));
    SendWho(request, r);
  });
  const auto repository = std::make_shared<FeatureRepository>();
  const auto transport = MakeTransport(server, repository);
  // A request that is being made can still go out until the transport is told.
  const auto change = [&](const std::string& snack, milliseconds untold) {
    repository->impl().ChangeContext(Attributes(snack));
    std::this_thread::sleep_for(untold);
    transport->ContextChanged();
  };
  repository->impl().ChangeContext(Attributes("pastry"));
  transport->Start();
  for (int round = 0; round < 3; ++round) {
    for (int gap = 0; gap <= 30; ++gap) {
      const std::string n = std::to_string(round * 100 + gap);
      change("char-siu" + n, 0ms);
      std::this_thread::sleep_for(milliseconds(gap));
      change("mango" + n, milliseconds(round * 2));
      ASSERT_TRUE(repository->impl().WaitForFeatures(
          std::chrono::steady_clock::now() + 5s));
      EXPECT_EQ(repository->impl().Evaluate("who", {}, {}).value,
                SnackHeader("mango" + n));
    }
  }
  transport->Close();
  const auto requests = server.requests();
  EXPECT_GT(requests.size(), 93);
  for (const Request& request : requests) {
    const std::string header = request.Header("x-featurehub");
    EXPECT_NE(header, "");
    EXPECT_THAT(request.target,
                HasSubstr("contextSha=" + internal::ContextSha(header) + "&"));
  }
}

// Conformance superseded-rejection. The answer comes once the context has
// changed, but before the transport is told so and gives the request up.
TEST_P(ContextChangeTest, ARejectionOfAnEarlierContextsRequest) {
  enum class Answer { kRejected, kStale, kStaleWithFeatures, kFailure };
  for (const Answer answer : {Answer::kRejected, Answer::kStale,
                              Answer::kStaleWithFeatures, Answer::kFailure}) {
    for (const bool rejected_too : {false, true}) {
      SCOPED_TRACE(static_cast<int>(answer));
      std::atomic<bool> changed{false};
      TestServer server([&](const Request& request, int, Reply& r) {
        if (request.Header("x-featurehub") != SnackHeader("char-siu")) {
          return rejected_too ? r.Send(403) : SendWho(request, r);
        }
        Eventually([&changed] { return changed.load(); });
        if (answer == Answer::kRejected) return r.Send(403);
        const json features =
            json::array({Feature("1", "who", 1, "STRING", "char-siu")});
        if (!Streaming()) {
          return r.Send(236, answer == Answer::kStale ? "" : Body(features));
        }
        r.Stream();
        if (answer == Answer::kStaleWithFeatures) {
          r.Event("features", features.dump());
        }
        answer == Answer::kFailure ? r.Event("failure", "{}")
                                   : r.Event("config", R"({"edge.stale":true})");
        r.Hang();
      });
      const auto repository = std::make_shared<FeatureRepository>();
      const auto transport = MakeTransport(server, repository);
      FeatureRepository::Impl& impl = repository->impl();
      impl.ChangeContext(Attributes("char-siu"));
      transport->Start();
      ASSERT_TRUE(Eventually([&] { return server.request_count() == 1; }));
      impl.ChangeContext(Attributes("mango"));
      changed = true;
      std::this_thread::sleep_for(100ms);  // for it to have arrived
      if (!rejected_too) {
        EXPECT_FALSE(repository->connection_failed());
      }
      EXPECT_FALSE(repository->environment_stale());
      transport->ContextChanged();
      EXPECT_EQ(impl.WaitForFeatures(std::chrono::steady_clock::now() + 5s),
                !rejected_too);
      EXPECT_EQ(repository->connection_failed(), rejected_too);
      EXPECT_FALSE(repository->environment_stale());
      const auto requests = server.requests();
      EXPECT_EQ(requests.size(), 2);
      EXPECT_EQ(requests.back().Header("x-featurehub"), SnackHeader("mango"));
      if (!rejected_too) {
        EXPECT_EQ(impl.Evaluate("who", {}, {}).value, SnackHeader("mango"));
      }
      transport->Close();
    }
  }
}

// Conformance client-default-headers.
TEST_P(ContextChangeTest, HeadersSetOnTheHandleAreNotSent) {
  TestServer server(
      [](const Request& request, int, Reply& r) { SendWho(request, r); });
  const auto free_list = [](curl_slist* list) { curl_slist_free_all(list); };
  curl_slist* list = curl_slist_append(nullptr, "x-featurehub: snack=evil");
  list = curl_slist_append(list, "If-None-Match: evil");
  list = curl_slist_append(list, "Last-Event-ID: evil");
  const std::unique_ptr<curl_slist, decltype(free_list)> headers(list, free_list);
  for (const char* const key : {kClientKey, kServerKey}) {
    ProviderOptions options = Options(server);
    options.api_key = key;
    options.configure_curl = [&headers](void* curl) {
      curl_easy_setopt(static_cast<CURL*>(curl), CURLOPT_HTTPHEADER,
                       headers.get());
    };
    ASSERT_TRUE(Make(options)->Init(Eating("mango")).ok());
    const Request request = server.requests().back();
    EXPECT_EQ(request.Header("x-featurehub"),
              key == kServerKey ? SnackHeader("mango") : "");
    EXPECT_FALSE(request.Has("if-none-match"));
    EXPECT_FALSE(request.Has("last-event-id"));
  }
}

INSTANTIATE_TEST_SUITE_P(Transports, ContextChangeTest,
                         Values(ConnectMode::kStreaming,
                                ConnectMode::kActivePolling,
                                ConnectMode::kPassivePolling),
                         [](const auto& mode) -> std::string {
                           switch (mode.param) {
                             case ConnectMode::kStreaming:
                               return "Streaming";
                             case ConnectMode::kActivePolling:
                               return "ActivePolling";
                             case ConnectMode::kPassivePolling:
                               return "PassivePolling";
                           }
                           return "";
                         });

}  // namespace
}  // namespace featurehub::testing
