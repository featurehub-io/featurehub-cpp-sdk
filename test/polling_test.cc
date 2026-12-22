#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <future>

#include "test/provider_util.h"

namespace featurehub::testing {
namespace {

using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Not;
using nlohmann::json;
using Reply = TestServer::Reply;

const std::string kPastry = Body(json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));

// The feature "who" evaluated for the request's user.
std::string WhoBody(const Request& request) {
  return Body(json::array({Feature("1", "who", 1, "STRING", request.Header("x-featurehub"))}));
}

TEST(Polling, Request) {
  TestServer server([](const Request&, int, Reply& r) { r.Send(200, kPastry); });
  ProviderOptions options = PollingOptions(server, 0ms);
  options.headers = {{"x-gateway", "omu&co"},
                     {"X-FeatureHub", "userkey=evil"},
                     {"if-none-match", "evil"},
                     {"LAST-EVENT-ID", "evil"}};
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  const Request request = server.requests().at(0);
  EXPECT_EQ(request.target,
            "/features?apiKey=default%2Fisaan%2Fling*orm&contextSha=0&"
            "sdk_version=2");
  EXPECT_EQ(request.Header("x-gateway"), "omu&co");
  EXPECT_FALSE(request.Has("x-featurehub"));
  EXPECT_FALSE(request.Has("if-none-match"));
  EXPECT_FALSE(request.Has("last-event-id"));
  EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
}

TEST(Polling, EveryIntervalFromTheEndOfEachPoll) {
  TestServer server([](const Request&, int, Reply& r) {
    r.Wait(300ms);
    r.Send(200, kPastry);
  });
  const auto provider = Make(PollingOptions(server, 300ms));
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  ASSERT_TRUE(Eventually([&] { return server.request_count() >= 4; }));
  const auto requests = server.requests();
  for (size_t i = 1; i < 4; ++i) {
    EXPECT_GE(requests[i].at - requests[i - 1].at, 590ms);
  }
}

TEST(Polling, AnIntervalOf0PollsOnce) {
  for (const ConnectMode mode :
       {ConnectMode::kActivePolling, ConnectMode::kPassivePolling}) {
    TestServer server([](const Request&, int, Reply& r) {
      r.Send(200, R"([{"id":"isaan","pollInterval":5,"features":[]}])");
    });
    const auto provider = Make(PollingOptions(server, 0ms, kClientKey, mode));
    ASSERT_TRUE(provider->Init(User("ling")).ok());
    for (int i = 0; i < 10; ++i) {
      Read(*provider, "kwong", User("ling"));
      std::this_thread::sleep_for(20ms);
    }
    EXPECT_EQ(server.request_count(), 1);
    EXPECT_FALSE(provider->connection_failed());
  }
}

TEST(Polling, PassiveFetchesOnlyWhenRead) {
  TestServer server([](const Request&, int n, Reply& r) {
    r.Send(200, Body(json::array({Feature("1", "kwong", n, "NUMBER", n)})));
  });
  const auto provider = Make(
      PollingOptions(server, 400ms, kClientKey, ConnectMode::kPassivePolling));
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  const auto read = [&] {
    return (*provider->GetIntegerEvaluation("kwong", 0, User("ling")))->GetValue();
  };
  EXPECT_EQ(read(), 1);
  std::this_thread::sleep_for(500ms);
  EXPECT_EQ(server.request_count(), 1);
  EXPECT_EQ(read(), 2);  // waits for the new ones
  EXPECT_EQ(read(), 2);
}

TEST(Polling, APassiveFailureWaitsOutTheInterval) {
  TestServer server([](const Request&, int n, Reply& r) {
    n == 1 ? r.Send(200, kPastry) : r.Send(503);
  });
  const auto provider = Make(
      PollingOptions(server, 300ms, kClientKey, ConnectMode::kPassivePolling));
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  std::this_thread::sleep_for(320ms);
  for (int i = 0; i < 20; ++i) {
    EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
  }
  EXPECT_EQ(server.request_count(), 2);
}

// Only reads ask for features, so they have to when there are none.
TEST(Polling, PassiveRecoversFromAFailedStart) {
  for (const char* const key : {kClientKey, kServerKey}) {
    TestServer server([](const Request&, int n, Reply& r) {
      n < 3 ? r.Send(503) : r.Send(200, kPastry);
    });
    ProviderOptions options =
        PollingOptions(server, 200ms, key, ConnectMode::kPassivePolling);
    options.wait_for_ready = 100ms;
    const auto provider = Make(options);
    EventLog log(*provider);
    EXPECT_FALSE(provider->Init(User("ling")).ok());
    for (int i = 0; i < 20; ++i) Read(*provider, "kwong", User("ling"));
    EXPECT_LE(server.request_count(), 2);  // at most once an interval
    EXPECT_TRUE(Eventually(
        [&] { return Read(*provider, "kwong", User("ling")) == "pastry"; }));
    EXPECT_EQ(log.events(),
              (std::vector<std::string>{"ERROR GENERAL", "READY"}));
    EXPECT_EQ(server.request_count(), 3);
  }
}

TEST(Polling, PassiveRecoversFromAFailedContextChange) {
  TestServer server([](const Request& request, int n, Reply& r) {
    if (n == 2 || n == 3) return r.Send(503);
    r.Send(200, Body(json::array({Feature("1", "who", 1, "STRING",
                                          request.Header("x-featurehub"))})));
  });
  ProviderOptions options =
      PollingOptions(server, 300ms, kServerKey, ConnectMode::kPassivePolling);
  options.wait_for_ready = 100ms;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_FALSE(provider->SetContext(User("orm")).ok());
  ASSERT_EQ(server.request_count(), 2);
  // Not before the interval has passed, and then once an interval.
  EXPECT_EQ(Read(*provider, "who", User("orm")), "always wonder");
  EXPECT_EQ(server.request_count(), 2);
  EXPECT_TRUE(Eventually([&] {
    return Read(*provider, "who", User("orm")) == "userkey=orm";
  }));
  EXPECT_EQ(server.request_count(), 4);
}

TEST(Polling, Etags) {
  TestServer server([](const Request&, int n, Reply& r) {
    if (n == 1) {
      r.Send(200, kPastry, "ETag: \"uni\"\r\n");
    } else if (n == 2) {
      r.Send(200, "[broken", "ETag: \"tofu\"\r\n");
    } else {
      r.Send(n == 3 ? 304 : 500);
    }
  });
  const auto provider = Make(PollingOptions(server, 20ms));
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  ASSERT_TRUE(Eventually([&] { return server.request_count() >= 5; }));
  const auto requests = server.requests();
  EXPECT_FALSE(requests[0].Has("if-none-match"));
  for (int i = 1; i < 5; ++i) {
    EXPECT_EQ(requests[i].Header("if-none-match"), "\"uni\"") << i;
  }
}

TEST(Polling, EveryEnvironmentTogether) {
  TestServer server([](const Request&, int, Reply& r) {
    r.Send(200, json({{{"id", "a"}, {"features", json::array({Feature("1", "ling", 1, "STRING", "uni")})}},
                      nullptr,
                      {{"id", "b"}, {"features", json::array({Feature("2", "orm", 1, "STRING", "tofu")})}},
                      {{"id", "c"}, {"features", nullptr}}})
                    .dump());
  });
  const auto provider = Make(PollingOptions(server, 0ms));
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_EQ(Read(*provider, "ling", User("x")), "uni");
  EXPECT_EQ(Read(*provider, "orm", User("x")), "tofu");
}

TEST(Polling, ABodyThatIsNotFeatureHubsChangesNothing) {
  const std::vector<std::string> bodies = {
      kPastry, R"({"id":"e1","features":[]})", R"(["e1"])",
      R"([{"id":"e1","features":{"key":"f1"}}])", "<html>", ""};
  TestServer server([&bodies](const Request&, int n, Reply& r) {
    r.Send(200, bodies[std::min<size_t>(n, bodies.size()) - 1]);
  });
  const auto provider = Make(PollingOptions(server, 10ms));
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  ASSERT_TRUE(Eventually([&] { return server.request_count() > 7; }));
  EXPECT_EQ(Read(*provider, "kwong", User("x")), "pastry");
  EXPECT_THAT(log.events(), ElementsAre("READY"));
}

TEST(Polling, TheServersInterval) {
  ::setenv("FEATUREHUB_TEST_POLLING", "true", 1);  // so that 1 second is used
  TestServer server([](const Request&, int n, Reply& r) {
    if (n == 1) {
      r.Send(200, R"([{"id":"a","pollInterval":0,"features":[]},
                      {"id":"b","pollInterval":2,"features":[]},
                      {"id":"c","pollInterval":1,"features":[]}])");
    } else if (n == 2) {
      r.Send(500, R"([{"id":"a","pollInterval":60}])");  // changes nothing
    } else {
      r.Send(200, R"([{"id":"a","features":[]}])", "Cache-Control: max-age=60\r\n");
    }
  });
  const auto provider = Make(PollingOptions(server, 50ms));
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  ASSERT_TRUE(Eventually([&] { return server.request_count() >= 5; }));
  const auto r = server.requests();
  EXPECT_GE(r[1].at - r[0].at, 950ms);
  EXPECT_GE(r[2].at - r[1].at, 950ms);
  EXPECT_LT(r[4].at - r[3].at, 700ms);  // back to the configured one
}

TEST(Polling, AnIntervalBelow5SecondsFromTheServerIsIgnored) {
  TestServer server([](const Request&, int, Reply& r) {
    r.Send(200, R"([{"id":"a","pollInterval":4,"features":[]}])");
  });
  const auto provider = Make(PollingOptions(server, 50ms));
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_TRUE(Eventually([&] { return server.request_count() >= 5; }));
}

TEST(Polling, RejectedBeforeFeatures) {
  for (const int status : {400, 401, 404, 429}) {
    TestServer server(
        [status](const Request&, int, Reply& r) { r.Send(status); });
    const auto provider = Make(PollingOptions(server, 10ms));
    EventLog log(*provider);
    EXPECT_FALSE(provider->Init(User("ling")).ok());
    EXPECT_THAT(log.events(), ElementsAre("ERROR PROVIDER_FATAL"));
    EXPECT_TRUE(provider->connection_failed());
    const auto details = *provider->GetStringEvaluation("kwong", "d", User("x"));
    EXPECT_EQ(details->GetErrorCode(), openfeature::ErrorCode::kProviderFatal);
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(server.request_count(), 1);
  }
}

TEST(Polling, RejectedAfterFeatures) {
  TestServer server([](const Request&, int n, Reply& r) {
    n == 1   ? r.Send(200, kPastry)
    : n == 2 ? r.Send(500)
             : r.Send(401);
  });
  const auto provider = Make(PollingOptions(server, 20ms));
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  ASSERT_TRUE(Eventually([&] { return log.events().size() == 2; }));
  std::this_thread::sleep_for(100ms);
  EXPECT_THAT(log.events(), ElementsAre("READY", "STALE"));
  EXPECT_EQ(server.request_count(), 3);
  EXPECT_EQ(Read(*provider, "kwong", User("x")), "pastry");
}

TEST(Polling, AStaleEnvironment) {
  TestServer server(
      [](const Request&, int, Reply& r) { r.Send(236, kPastry); });
  const auto provider = Make(PollingOptions(server, 10ms));
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  std::this_thread::sleep_for(100ms);
  EXPECT_THAT(log.events(), ElementsAre("READY", "STALE"));
  EXPECT_TRUE(provider->environment_stale());
  EXPECT_FALSE(provider->connection_failed());
  EXPECT_EQ(server.request_count(), 1);
  const auto details = *provider->GetStringEvaluation("kwong", "d", User("x"));
  EXPECT_EQ(details->GetValue(), "pastry");
  EXPECT_EQ(details->GetReason(), openfeature::Reason::kStatic);
}

TEST(Polling, ServerEvaluatedContexts) {
  TestServer server([](const Request& request, int, Reply& r) {
    r.Send(200, WhoBody(request), "ETag: \"" + request.Header("x-featurehub") + "\"\r\n");
  });
  const auto provider = Make(PollingOptions(server, 60s, kServerKey));
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_EQ(Read(*provider, "who", User("ling")), "userkey=ling");
  EXPECT_EQ(server.request_count(), 1);
  EXPECT_EQ(Read(*provider, "who", User("orm")), "userkey=orm");
  EXPECT_EQ(Read(*provider, "who", User("orm")), "userkey=orm");
  EXPECT_EQ(Read(*provider, "who", User("ling")), "userkey=ling");
  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 3);
  for (const Request& request : requests) {
    EXPECT_FALSE(request.Has("if-none-match"));  // it was another context's
    EXPECT_THAT(request.target, Not(HasSubstr("contextSha=0&")));
  }
  EXPECT_NE(requests[0].target, requests[1].target);
  EXPECT_THAT(log.events(), ElementsAre("READY"));
}

TEST(Polling, EachContextGetsItsOwnValuesUnderContention) {
  TestServer server([](const Request& request, int, Reply& r) {
    r.Wait(5ms);
    r.Send(200, WhoBody(request));
  });
  const auto provider = Make(PollingOptions(server, 60s, kServerKey));
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  std::vector<std::thread> threads;
  for (const std::string name : {"ling", "orm", "fwend", "fiona"}) {
    threads.emplace_back([&provider, name] {
      for (int i = 0; i < 10; ++i) {
        EXPECT_EQ(Read(*provider, "who", User(name)), "userkey=" + name);
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
}

TEST(Polling, ALateContextIsWaitedForAgain) {
  TestServer server([](const Request& request, int n, Reply& r) {
    if (n == 2) r.Wait(500ms);
    r.Send(200, WhoBody(request));
  });
  ProviderOptions options = PollingOptions(server, 60s, kServerKey);
  options.wait_for_ready = 300ms;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  const auto details = *provider->GetStringEvaluation("who", "d", User("orm"));
  EXPECT_EQ(details->GetValue(), "d");
  EXPECT_EQ(details->GetErrorCode(), openfeature::ErrorCode::kProviderNotReady);
  EXPECT_EQ(Read(*provider, "who", User("orm")), "userkey=orm");
  EXPECT_EQ(server.request_count(), 2);  // asked once
}

TEST(Polling, AfterStoppingOnlyTheHeldContextResolves) {
  TestServer server([](const Request& request, int n, Reply& r) {
    n == 1 ? r.Send(200, WhoBody(request)) : r.Send(403);
  });
  const auto provider = Make(PollingOptions(server, 60s, kServerKey));
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 2; ++i) {
    const auto orm = *provider->GetStringEvaluation("who", "d", User("orm"));
    EXPECT_EQ(orm->GetErrorCode(), openfeature::ErrorCode::kProviderNotReady);
    EXPECT_EQ(Read(*provider, "who", User("ling")), "userkey=ling");
  }
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);  // no waiting
  EXPECT_EQ(server.request_count(), 2);
  EXPECT_THAT(log.events(), ElementsAre("READY", "STALE"));
}

TEST(Polling, AskingForAContextAgain) {
  std::atomic<bool> failing{true};
  TestServer server([&failing](const Request& request, int n, Reply& r) {
    n > 1 && failing ? r.Send(500) : r.Send(200, WhoBody(request));
  });
  ProviderOptions options = PollingOptions(server, 0ms, kServerKey);
  options.wait_for_ready = 200ms;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_FALSE(provider->SetContext(User("orm")).ok());
  EXPECT_EQ(server.request_count(), 2);
  failing = false;
  // Resolving does not ask again, as the interval is 0; setting the context does.
  EXPECT_EQ(Read(*provider, "who", User("orm")), "always wonder");
  EXPECT_EQ(server.request_count(), 2);
  EXPECT_TRUE(provider->SetContext(User("orm")).ok());
  EXPECT_EQ(server.request_count(), 3);
  EXPECT_TRUE(provider->SetContext(User("orm")).ok());
  EXPECT_EQ(server.request_count(), 3);  // held
}

TEST(Polling, WaitsAreBounded) {
  TestServer hanging([](const Request&, int, Reply& r) { r.Hang(); });
  ProviderOptions options = PollingOptions(hanging, 60s);
  options.request_timeout = 0ms;
  options.wait_for_ready = 200ms;
  auto provider = Make(options);
  EventLog log(*provider);
  auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(provider->Init(User("ling")).ok());
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
  EXPECT_THAT(log.events(), ElementsAre("ERROR GENERAL"));
  start = std::chrono::steady_clock::now();
  ASSERT_TRUE(provider->Shutdown().ok());
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);

  TestServer server([](const Request&, int n, Reply& r) {
    n == 1 ? r.Send(200, kPastry) : r.Hang();
  });
  options = PollingOptions(server, 50ms, kClientKey, ConnectMode::kPassivePolling);
  options.request_timeout = 0ms;
  options.wait_for_ready = 200ms;
  provider = Make(options);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  std::this_thread::sleep_for(60ms);
  start = std::chrono::steady_clock::now();
  EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
}

TEST(Polling, ATimedOutRequestIsRetried) {
  TestServer server([](const Request&, int n, Reply& r) {
    n == 1 ? r.Hang() : r.Send(200, kPastry);
  });
  ProviderOptions options = PollingOptions(server, 20ms);
  options.request_timeout = 100ms;
  const auto provider = Make(options);
  EXPECT_TRUE(provider->Init(User("ling")).ok());
}

}  // namespace
}  // namespace featurehub::testing
