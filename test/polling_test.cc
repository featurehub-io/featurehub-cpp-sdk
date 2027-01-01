#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <future>
#include <map>

#include "test/provider_util.h"

namespace featurehub::testing {
namespace {

using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Not;
using nlohmann::json;
using Reply = TestServer::Reply;

const std::string kPastry = Body(json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));

// The feature "who", whose value is the context it was asked for with.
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

// The Edge URL's own query comes first, whether or not a "/" is before it.
TEST(Polling, AnEdgeUrlWithAQuery) {
  TestServer server([](const Request&, int, Reply& r) { r.Send(200, kPastry); });
  for (const char* const path : {"/edge?", "/edge/?"}) {
    ProviderOptions options = PollingOptions(server, 0ms);
    options.edge_url += std::string(path) + "tenant=omu%26co&sdk_version=1&b=tofu";
    ASSERT_TRUE(Make(options)->Init(User("ling")).ok());
    EXPECT_EQ(server.requests().back().target,
              "/edge/features?tenant=omu%26co&b=tofu&"
              "apiKey=default%2Fisaan%2Fling*orm&contextSha=0&sdk_version=2");
  }
  EXPECT_EQ(server.request_count(), 2);
}

TEST(Polling, TheEdgeUrlsEscapesAreSentAsTheyAre) {
  TestServer server([](const Request&, int, Reply& r) { r.Send(200, kPastry); });
  ProviderOptions options = PollingOptions(server, 0ms);
  options.edge_url += std::string("/edge/?") + kEscapes;
  ASSERT_TRUE(Make(options)->Init(User("ling")).ok());
  EXPECT_EQ(server.requests().at(0).target,
            std::string("/edge/features?") + kEscapes +
                "&apiKey=default%2Fisaan%2Fling*orm&contextSha=0&sdk_version=2");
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
    EXPECT_EQ(log.AtLeast(2),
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
      PollingOptions(server, 1s, kServerKey, ConnectMode::kPassivePolling);
  options.wait_for_ready = 200ms;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  EXPECT_FALSE(provider->SetContext(Eating("mango")).ok());
  ASSERT_EQ(server.request_count(), 2);
  // Not before the interval has passed, and then once an interval.
  EXPECT_EQ(Read(*provider, "who", Eating("mango")), "always wonder");
  EXPECT_EQ(server.request_count(), 2);
  EXPECT_TRUE(Eventually([&] {
    return Read(*provider, "who", Eating("mango")) == SnackHeader("mango");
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
  EXPECT_THAT(log.AtLeast(1), ElementsAre("READY"));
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
    EXPECT_THAT(log.AtLeast(1), ElementsAre("ERROR PROVIDER_FATAL"));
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
  EXPECT_THAT(log.AtLeast(2), ElementsAre("READY", "STALE"));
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
  EXPECT_THAT(log.AtLeast(2), ElementsAre("READY", "STALE"));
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
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  EXPECT_EQ(Read(*provider, "who", Eating("char-siu")), SnackHeader("char-siu"));
  EXPECT_EQ(server.request_count(), 1);
  EXPECT_EQ(Read(*provider, "who", Eating("mango")), SnackHeader("mango"));
  EXPECT_EQ(Read(*provider, "who", Eating("mango")), SnackHeader("mango"));
  EXPECT_EQ(Read(*provider, "who", Eating("char-siu")), SnackHeader("char-siu"));
  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 3);
  for (const Request& request : requests) {
    EXPECT_FALSE(request.Has("if-none-match"));  // it was another context's
    EXPECT_THAT(request.target, Not(HasSubstr("contextSha=0&")));
  }
  EXPECT_NE(requests[0].target, requests[1].target);
  EXPECT_THAT(log.AtLeast(1), ElementsAre("READY"));
}

TEST(Polling, EachContextGetsItsOwnValuesUnderContention) {
  TestServer server([](const Request& request, int, Reply& r) {
    r.Wait(5ms);
    r.Send(200, WhoBody(request));
  });
  const auto provider = Make(PollingOptions(server, 60s, kServerKey));
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  std::vector<std::thread> threads;
  for (const std::string snack : {"char-siu", "mango", "juad", "pastry"}) {
    threads.emplace_back([&provider, snack] {
      for (int i = 0; i < 10; ++i) {
        EXPECT_EQ(Read(*provider, "who", Eating(snack)), SnackHeader(snack));
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
}

TEST(Polling, AReadNeverGivesAnotherContextsValue) {
  for (const ConnectMode mode :
       {ConnectMode::kStreaming, ConnectMode::kActivePolling,
        ConnectMode::kPassivePolling}) {
    SCOPED_TRACE(static_cast<int>(mode));
    TestServer server([mode](const Request& request, int, Reply& r) {
      if (mode != ConnectMode::kStreaming) {
        return r.Send(200, WhoBody(request));
      }
      r.Stream();
      r.Event("features", json::array({Feature("1", "who", 1, "STRING",
                                               request.Header("x-featurehub"))})
                              .dump());
      (void)r.WaitForDrop();
    });
    const auto provider = Make(PollingOptions(server, 5ms, kServerKey, mode));
    ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
    std::atomic<int> right{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 16; ++i) {
      threads.emplace_back([&, i] {
        const std::string snack = i % 2 == 0 ? "char-siu" : "mango";
        // Few enough not to use up the machine's local ports.
        for (int read = 0; read < 30; ++read) {
          if (i >= 12) (void)provider->SetContext(Eating(snack));
          const std::string value = Read(*provider, "who", Eating(snack));
          if (value == SnackHeader(snack)) {
            ++right;
          } else {
            EXPECT_EQ(value, "always wonder");
          }
        }
      });
    }
    for (std::thread& thread : threads) thread.join();
    EXPECT_GT(right, 16);
  }
}

TEST(Polling, ALateContextIsWaitedForAgain) {
  TestServer server([](const Request& request, int n, Reply& r) {
    if (n == 2) r.Wait(500ms);
    r.Send(200, WhoBody(request));
  });
  ProviderOptions options = PollingOptions(server, 60s, kServerKey);
  options.wait_for_ready = 300ms;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  const auto details = *provider->GetStringEvaluation("who", "d", Eating("mango"));
  EXPECT_EQ(details->GetValue(), "d");
  EXPECT_EQ(details->GetErrorCode(), openfeature::ErrorCode::kProviderNotReady);
  EXPECT_EQ(Read(*provider, "who", Eating("mango")), SnackHeader("mango"));
  EXPECT_EQ(server.request_count(), 2);  // asked once
}

TEST(Polling, AfterStoppingOnlyTheHeldContextResolves) {
  TestServer server([](const Request& request, int n, Reply& r) {
    n == 1 ? r.Send(200, WhoBody(request)) : r.Send(403);
  });
  const auto provider = Make(PollingOptions(server, 60s, kServerKey));
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 2; ++i) {
    const auto mango = *provider->GetStringEvaluation("who", "d", Eating("mango"));
    EXPECT_EQ(mango->GetErrorCode(), openfeature::ErrorCode::kProviderNotReady);
    EXPECT_EQ(Read(*provider, "who", Eating("char-siu")), SnackHeader("char-siu"));
  }
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);  // no waiting
  EXPECT_EQ(server.request_count(), 2);
  EXPECT_THAT(log.AtLeast(2), ElementsAre("READY", "STALE"));
}

TEST(Polling, AskingForAContextAgain) {
  std::atomic<bool> failing{true};
  TestServer server([&failing](const Request& request, int n, Reply& r) {
    n > 1 && failing ? r.Send(500) : r.Send(200, WhoBody(request));
  });
  ProviderOptions options = PollingOptions(server, 0ms, kServerKey);
  options.wait_for_ready = 200ms;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  EXPECT_FALSE(provider->SetContext(Eating("mango")).ok());
  EXPECT_EQ(server.request_count(), 2);
  failing = false;
  // Resolving does not ask again, as the interval is 0; setting the context does.
  EXPECT_EQ(Read(*provider, "who", Eating("mango")), "always wonder");
  EXPECT_EQ(server.request_count(), 2);
  EXPECT_TRUE(provider->SetContext(Eating("mango")).ok());
  EXPECT_EQ(server.request_count(), 3);
  EXPECT_TRUE(provider->SetContext(Eating("mango")).ok());
  EXPECT_EQ(server.request_count(), 3);  // held
}

TEST(Polling, OneContextAskedForByManyThreadsIsOneRequest) {
  // With and without a context change that comes while the provider starts.
  for (const bool starting : {false, true}) {
    for (const bool failing : {false, true}) {
      SCOPED_TRACE((starting ? "starting" : "started") +
                   std::string(failing ? ", failing" : ""));
      std::atomic<int> asking{0};
      TestServer server([&](const Request& request, int n, Reply& r) {
        if (!starting && n == 1) return r.Send(200, WhoBody(request));
        // Answers once every thread has asked: asking after a failure is new.
        if (!starting || (failing && n == 1)) {
          Eventually([&asking] { return asking == 20; });
          r.Wait(100ms);
        }
        failing ? r.Send(503) : r.Send(200, WhoBody(request));
      });
      ProviderOptions options = PollingOptions(server, 0ms, kServerKey);
      options.wait_for_ready = 1s;
      const auto provider = Make(options);
      if (!starting) ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
      std::vector<std::thread> threads;
      std::atomic<int> succeeded{0};
      for (int i = 0; i < 20; ++i) {
        threads.emplace_back([&, i] {
          // Some join while the request is in flight.
          std::this_thread::sleep_for(milliseconds(starting ? 0 : i));
          ++asking;
          const bool ok = starting ? provider->Init(Eating("mango")).ok()
                                   : provider->SetContext(Eating("mango")).ok();
          if (ok) ++succeeded;
        });
      }
      for (std::thread& thread : threads) thread.join();
      EXPECT_EQ(succeeded, failing ? 0 : 20);
      const int expected = starting ? 1 : 2;
      EXPECT_EQ(server.request_count(), expected);
      // Asking once it has failed is a new request; when held it is none.
      (void)provider->SetContext(Eating("mango"));
      EXPECT_EQ(server.request_count(), expected + (failing ? 1 : 0));
    }
  }
}

// A start that was decided before a context change's request has finished.
TEST(Polling, AContextChangeWhileStartingIsOneRequest) {
  TestServer server([](const Request& request, int, Reply& r) {
    r.Send(200, WhoBody(request));
  });
  for (int i = 1; i <= 30; ++i) {
    const auto provider = Make(PollingOptions(server, 0ms, kServerKey));
    std::thread setter([&] {
      while (!provider->SetContext(Eating("mango")).ok()) std::this_thread::yield();
    });
    EXPECT_TRUE(provider->Init(Eating("mango")).ok());
    setter.join();
    EXPECT_EQ(server.request_count(), i);
  }
}

// How many requests were made for the context that was asked for most.
int MostForOneContext(const TestServer& server) {
  std::map<std::string, int> counts;
  int most = 0;
  for (const Request& request : server.requests()) {
    most = std::max(most, ++counts[request.Header("x-featurehub")]);
  }
  return most;
}

TEST(Polling, InitialisingWithAnotherContextNeverGivesTheFirstOnesValues) {
  for (const bool failing : {false, true}) {
    SCOPED_TRACE(failing ? "failing" : "slow");
    std::atomic<bool> answer{false};
    TestServer server([&](const Request& request, int, Reply& r) {
      if (request.Header("x-featurehub") == SnackHeader("mango")) {
        if (failing) return r.Send(503);
        while (!answer) r.Wait(5ms);
      }
      r.Send(200, WhoBody(request));
    });
    ProviderOptions options = PollingOptions(server, 0ms, kServerKey);
    options.wait_for_ready = 500ms;
    const auto provider = Make(options);
    // There is no source to ask before the provider is registered.
    EXPECT_FALSE(provider->SetContext(Eating("char-siu")).ok());
    EXPECT_EQ(server.request_count(), 0);
    ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
    ASSERT_TRUE(provider->SetContext(Eating("char-siu")).ok());
    (void)provider->Init(Eating("mango"));
    for (int i = 0; i < 3; ++i) {
      EXPECT_EQ(Read(*provider, "who", Eating("mango")), "always wonder");
    }
    answer = true;
    if (!failing) {
      EXPECT_TRUE(Eventually([&] {
        return Read(*provider, "who", Eating("mango")) == SnackHeader("mango");
      }));
    }
    EXPECT_EQ(Read(*provider, "who", Eating("char-siu")), SnackHeader("char-siu"));
  }
}

TEST(Polling, StartingAndChangingContextAtOnceIsOneRequestForEach) {
  TestServer server([](const Request& request, int, Reply& r) {
    r.Send(200, WhoBody(request));
  });
  for (int i = 0; i < 200; ++i) {
    // Each try has its own contexts, so that they can be counted at the end.
    const std::string before = "char-siu" + std::to_string(i);
    const std::string after = "mango" + std::to_string(i);
    const auto provider = Make(PollingOptions(server, 0ms, kServerKey));
    std::thread setter([&] {
      if (i % 2 == 0) std::this_thread::sleep_for(std::chrono::microseconds(i * 5));
      while (!provider->SetContext(Eating(after)).ok()) std::this_thread::yield();
    });
    EXPECT_TRUE(provider->Init(Eating(before)).ok());
    setter.join();
    ASSERT_EQ(Read(*provider, "who", Eating(after)), SnackHeader(after));
  }
  EXPECT_EQ(MostForOneContext(server), 1);
}

TEST(Polling, QuickContextChangesAreOneRequestForEach) {
  for (const bool at_once : {true, false}) {
    SCOPED_TRACE(at_once ? "at once" : "one by one");
    TestServer server([](const Request& request, int n, Reply& r) {
      if (n > 1) r.Wait(20ms);
      r.Send(200, WhoBody(request));
    });
    ProviderOptions options = PollingOptions(server, 0ms, kServerKey);
    options.wait_for_ready = 5s;
    const auto provider = Make(options);
    ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
    std::vector<std::thread> threads;
    for (const std::string snack : {"noodles", "pastry", "uni", "tofu", "mango"}) {
      threads.emplace_back([&provider, snack] {
        EXPECT_TRUE(provider->SetContext(Eating(snack)).ok());
      });
      if (!at_once) threads.back().join();
    }
    for (std::thread& thread : threads) {
      if (thread.joinable()) thread.join();
    }
    if (at_once) {  // one replaced at once need not be asked for
      EXPECT_LE(server.request_count(), 6);
      EXPECT_GE(server.request_count(), 2);
    } else {
      EXPECT_EQ(server.request_count(), 6);
    }
    EXPECT_EQ(MostForOneContext(server), 1);
  }
}

TEST(Polling, ContextsReplacedBeforeTheyAreAnswered) {
  TestServer server([](const Request& request, int n, Reply& r) {
    if (n > 1) r.Wait(750ms);
    r.Send(200, WhoBody(request));
  });
  ProviderOptions options = PollingOptions(server, 0ms, kServerKey);
  options.wait_for_ready = 500ms;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  for (const std::string snack : {"noodles", "pastry", "uni", "tofu"}) {
    EXPECT_FALSE(provider->SetContext(Eating(snack)).ok());
  }
  EXPECT_TRUE(Eventually([&] {
    return Read(*provider, "who", Eating("tofu")) == SnackHeader("tofu");
  }));
  EXPECT_EQ(server.request_count(), 5);
  EXPECT_EQ(MostForOneContext(server), 1);
}

// Conformance stale-unreadable-body.
TEST(Polling, AnUnreadableStaleAnswerIsAnErrorLikeAnyOther) {
  TestServer server([](const Request&, int n, Reply& r) {
    n == 1 ? r.Send(236, "{cut") : r.Send(236, kPastry);
  });
  const auto provider = Make(PollingOptions(server, 100ms));
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
  EXPECT_TRUE(Eventually([&] { return provider->environment_stale(); }));
  std::this_thread::sleep_for(250ms);
  EXPECT_EQ(server.request_count(), 2);
}

// Conformance initialisation-zero-interval.
TEST(Polling, InitialisingEndsWhenTheOnlyRequestFails) {
  for (const ConnectMode mode :
       {ConnectMode::kActivePolling, ConnectMode::kPassivePolling}) {
    for (const char* const key : {kClientKey, kServerKey}) {
      TestServer server([](const Request&, int, Reply& r) { r.Send(503); });
      ProviderOptions options = PollingOptions(server, 0ms, key, mode);
      options.wait_for_ready = 20s;
      const auto provider = Make(options);
      EventLog log(*provider);
      const auto start = std::chrono::steady_clock::now();
      EXPECT_FALSE(provider->Init(User("ling")).ok());
      EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
      EXPECT_EQ(log.events(), std::vector<std::string>{"ERROR GENERAL"});
      // A store can still bring features.
      EXPECT_FALSE(provider->connection_failed());
      EXPECT_EQ(server.request_count(), 1);
    }
  }
}

// The only request failed: initialising again makes another, with either key.
TEST(Polling, InitialisingAgainAfterAFailureAsksAgain) {
  for (const char* const key : {kClientKey, kServerKey}) {
    for (const ConnectMode mode :
         {ConnectMode::kActivePolling, ConnectMode::kPassivePolling}) {
      SCOPED_TRACE(key);
      SCOPED_TRACE(static_cast<int>(mode));
      std::atomic<int> failures{2};
      TestServer server([&](const Request&, int, TestServer::Reply& r) {
        if (failures-- > 0) return r.Send(500);
        r.Send(200, Body(nlohmann::json::array(
                        {Feature("1", "kwong", 1, "STRING", "pastry")})));
      });
      const auto provider = Make(PollingOptions(server, 0ms, key, mode));
      EXPECT_FALSE(provider->Init(User("ling")).ok());
      EXPECT_FALSE(provider->Init(User("ling")).ok());
      EXPECT_EQ(server.request_count(), 2);
      EXPECT_TRUE(provider->Init(User("ling")).ok());
      EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
      // It is running now, and asks for nothing.
      EXPECT_TRUE(provider->Init(User("ling")).ok());
      EXPECT_EQ(server.request_count(), 3);
    }
  }
}

// The same when a store's features have made it ready.
TEST(Polling, InitialisingAgainWithAStoresFeaturesAsksAgain) {
  struct Store : FeatureStore {
    absl::Status Attach(const FeatureStoreTarget& target) override {
      target.repository->NotifyFeatures(
          json::array({Feature("1", "kwong", 0, "STRING", "stored")}),
          FeatureSource::kStore);
      return absl::OkStatus();
    }
  };
  for (const ConnectMode mode :
       {ConnectMode::kActivePolling, ConnectMode::kPassivePolling}) {
    SCOPED_TRACE(static_cast<int>(mode));
    TestServer server([](const Request&, int n, Reply& r) {
      n < 3 ? r.Send(503) : r.Send(200, kPastry);
    });
    ProviderOptions options = PollingOptions(server, 0ms, kClientKey, mode);
    options.stores = {std::make_shared<Store>()};
    const auto provider = Make(options);
    for (int requests = 1; requests <= 5; ++requests) {
      ASSERT_TRUE(provider->Init(User("ling")).ok());
      std::this_thread::sleep_for(100ms);
      EXPECT_EQ(server.request_count(), std::min(requests, 3));
      EXPECT_EQ(Read(*provider, "kwong", User("ling")),
                requests < 3 ? "stored" : "pastry");
    }
  }
}

// Conformance polling-zero-interval, with a server-evaluated key: what has to
// have succeeded is a request of the connection in use, and the new request has
// the user's current plan, whatever the provider is initialised with.
TEST(Polling, InitialisingARunningUsersProviderAgain) {
  struct Store : FeatureStore {
    absl::Status Attach(const FeatureStoreTarget& target) override {
      target.repository->NotifyFeatures(
          json::array({Feature("1", "who", 0, "STRING", "stored")}),
          FeatureSource::kStore);
      return absl::OkStatus();
    }
  };
  const auto asked = [](const TestServer& server) {
    std::this_thread::sleep_for(100ms);
    std::vector<std::string> contexts;
    for (const Request& request : server.requests()) {
      contexts.push_back(request.Header("x-featurehub"));
    }
    return contexts;
  };
  const std::string free = SnackHeader("free");
  const std::string paid = SnackHeader("paid");
  for (const ConnectMode mode :
       {ConnectMode::kActivePolling, ConnectMode::kPassivePolling}) {
    for (const auto& again : {openfeature::EvaluationContext::Builder().Build(),
                              User("ling"), Eating("gold")}) {
      SCOPED_TRACE(static_cast<int>(mode));
      std::atomic<bool> fails{false};
      TestServer server([&](const Request& request, int, Reply& r) {
        fails ? r.Send(503) : r.Send(200, WhoBody(request));
      });
      ProviderOptions options = PollingOptions(server, 0ms, kServerKey, mode);
      options.stores = {std::make_shared<Store>()};
      options.wait_for_ready = 1s;
      const auto provider = Make(options);
      ASSERT_TRUE(provider->Init(Eating("free")).ok());
      EXPECT_EQ(asked(server), (std::vector<std::string>{free}));
      ASSERT_TRUE(provider->Shutdown().ok());
      fails = true;
      ASSERT_TRUE(provider->Init(Eating("free")).ok());
      EXPECT_EQ(asked(server), (std::vector<std::string>{free, free}));
      fails = false;
      EXPECT_TRUE(provider->Init(again).ok());
      EXPECT_EQ(asked(server), (std::vector<std::string>{free, free, free}));
      EXPECT_EQ(Read(*provider, "who", Eating("free")), free);
      EXPECT_TRUE(provider->Init(again).ok());
      EXPECT_EQ(asked(server).size(), 3);
      // A request has succeeded, so one that fails later is not made again.
      fails = true;
      EXPECT_FALSE(provider->SetContext(Eating("paid")).ok());
      fails = false;
      EXPECT_TRUE(provider->Init(again).ok());
      EXPECT_EQ(asked(server),
                (std::vector<std::string>{free, free, free, paid}));
    }
  }
}

// Conformance waiting-zero-interval.
TEST(Polling, WaitingEndsWhenTheOnlyRequestFails) {
  for (const ConnectMode mode :
       {ConnectMode::kActivePolling, ConnectMode::kPassivePolling}) {
    std::atomic<bool> failing{true};
    TestServer server([&failing](const Request& request, int n, Reply& r) {
      n > 1 && failing ? r.Send(503) : r.Send(200, WhoBody(request));
    });
    ProviderOptions options = PollingOptions(server, 0ms, kServerKey, mode);
    options.wait_for_ready = 20s;
    const auto provider = Make(options);
    ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 2; ++i) {
      const auto details =
          *provider->GetStringEvaluation("who", "d", Eating("mango"));
      EXPECT_EQ(details->GetErrorCode(),
                openfeature::ErrorCode::kProviderNotReady);
      EXPECT_EQ(server.request_count(), 2);
    }
    EXPECT_FALSE(provider->SetContext(Eating("mango")).ok());
    EXPECT_EQ(server.request_count(), 3);
    EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
    failing = false;
    EXPECT_TRUE(provider->SetContext(Eating("mango")).ok());
    EXPECT_EQ(server.request_count(), 4);
    EXPECT_EQ(Read(*provider, "who", Eating("mango")), SnackHeader("mango"));
  }
}

// Conformance waiting-asks-again: nothing but the one that waits can ask.
TEST(Polling, WhateverWaitsAsksAgain) {
  TestServer server([](const Request& request, int n, Reply& r) {
    n == 1 || n == 3 || n == 4 ? r.Send(503) : r.Send(200, WhoBody(request));
  });
  ProviderOptions options =
      PollingOptions(server, 200ms, kServerKey, ConnectMode::kPassivePolling);
  options.wait_for_ready = 10s;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  EXPECT_EQ(server.request_count(), 2);
  EXPECT_EQ(Read(*provider, "who", Eating("mango")), SnackHeader("mango"));
  const auto r = server.requests();
  ASSERT_EQ(r.size(), 5);
  for (const int i : {1, 3, 4}) {
    EXPECT_GE(r[i].at - r[i - 1].at, 195ms) << i;
    EXPECT_LT(r[i].at - r[i - 1].at, 3s) << i;
  }
  // With nobody waiting, only reads ask.
  std::this_thread::sleep_for(500ms);
  EXPECT_EQ(server.request_count(), 5);
}

TEST(Polling, ClosingEndsAWaitThatAsksAgain) {
  TestServer server([](const Request& request, int n, Reply& r) {
    n > 1 ? r.Send(503) : r.Send(200, WhoBody(request));
  });
  ProviderOptions options =
      PollingOptions(server, 50ms, kServerKey, ConnectMode::kPassivePolling);
  options.wait_for_ready = 30s;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  const auto start = std::chrono::steady_clock::now();
  std::thread closer([&] {
    Eventually([&] { return server.request_count() >= 4; });
    EXPECT_TRUE(provider->Shutdown().ok());
  });
  const auto details =
      *provider->GetStringEvaluation("who", "d", Eating("mango"));
  EXPECT_EQ(details->GetErrorCode(), openfeature::ErrorCode::kProviderNotReady);
  closer.join();
  EXPECT_LT(std::chrono::steady_clock::now() - start, 10s);
}

// The interval in force after a failure is FeatureHub's, here a longer one.
TEST(Polling, AFailureWaitsForFeatureHubsInterval) {
  ::setenv("FEATUREHUB_TEST_POLLING", "true", 1);  // allows 1 second
  TestServer server([](const Request&, int n, Reply& r) {
    json environment = json::parse(kPastry);
    environment[0]["pollInterval"] = 1;
    n == 2 ? r.Send(503) : r.Send(200, environment.dump());
  });
  const auto provider = Make(PollingOptions(server, 50ms, kClientKey,
                                            ConnectMode::kPassivePolling));
  ::unsetenv("FEATUREHUB_TEST_POLLING");
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_TRUE(Eventually([&] {
    Read(*provider, "kwong", User("ling"));
    return server.request_count() == 3;
  }));
  const auto r = server.requests();
  EXPECT_GE(r[1].at - r[0].at, 995ms);
  EXPECT_GE(r[2].at - r[1].at, 995ms);
}

// Conformance first-request-has-context and read-before-initialisation.
TEST(Polling, TheFirstRequestHasTheContext) {
  for (const ConnectMode mode :
       {ConnectMode::kActivePolling, ConnectMode::kPassivePolling,
        ConnectMode::kStreaming}) {
    for (const auto interval : {0ms, 60000ms}) {
      TestServer server([mode](const Request& request, int, Reply& r) {
        r.Wait(50ms);
        if (mode != ConnectMode::kStreaming) return r.Send(200, WhoBody(request));
        r.Stream();
        r.Event("features", json::parse(WhoBody(request))[0]["features"].dump());
        (void)r.WaitForDrop();
      });
      const auto provider =
          Make(PollingOptions(server, interval, kServerKey, mode));
      const auto details =
          *provider->GetStringEvaluation("who", "d", Eating("mango"));
      EXPECT_EQ(details->GetErrorCode(),
                openfeature::ErrorCode::kProviderNotReady);
      std::this_thread::sleep_for(20ms);
      EXPECT_EQ(server.request_count(), 0);
      // Flags, held and not, are read all the while a context is on its way.
      const auto while_reading = [&](const char* snack, const auto& change) {
        std::atomic<bool> done{false};
        std::vector<std::thread> readers;
        for (const char* const flag : {"who", "always-wonder"}) {
          readers.emplace_back([&, flag] {
            while (!done) {
              (void)provider->GetStringEvaluation(flag, "d", Eating(snack));
              std::this_thread::sleep_for(1ms);
            }
          });
        }
        std::this_thread::sleep_for(5ms);
        EXPECT_TRUE(change().ok());
        done = true;
        for (std::thread& reader : readers) reader.join();
      };
      while_reading("mango", [&] { return provider->Init(Eating("mango")); });
      while_reading("tofu", [&] { return provider->SetContext(Eating("tofu")); });
      const auto requests = server.requests();
      ASSERT_EQ(requests.size(), 2);
      EXPECT_EQ(requests[0].Header("x-featurehub"), SnackHeader("mango"));
      EXPECT_EQ(requests[1].Header("x-featurehub"), SnackHeader("tofu"));
      for (const auto& request : requests) {
        EXPECT_THAT(request.target, Not(HasSubstr("contextSha=0&")));
      }
    }
  }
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
  EXPECT_THAT(log.AtLeast(1), ElementsAre("ERROR GENERAL"));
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

// Conformance polling-request-never-answered, and single-context: no request
// timeout, and FeatureHub never answers for one plan, or stops part way.
TEST(Polling, AContextChangeWhileARequestIsNeverAnswered) {
  for (const ConnectMode mode :
       {ConnectMode::kActivePolling, ConnectMode::kPassivePolling}) {
    for (const bool half : {false, true}) {
      SCOPED_TRACE(static_cast<int>(mode));
      SCOPED_TRACE(half);
      std::atomic<bool> dropped{false};
      TestServer server([&](const Request& request, int, Reply& r) {
        const std::string body = WhoBody(request);
        if (request.Header("x-featurehub") != SnackHeader("tofu")) {
          return r.Send(200, body);
        }
        const std::string answer =
            "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) +
            "\r\n\r\n" + body;
        if (half) r.Raw(answer.substr(0, answer.size() - body.size() / 2));
        dropped = r.WaitForDrop();
      });
      ProviderOptions options = PollingOptions(server, 60s, kServerKey, mode);
      options.request_timeout = 0ms;
      options.wait_for_ready = 500ms;
      const auto provider = Make(options);
      EXPECT_FALSE(provider->Init(Eating("tofu")).ok());
      // They share one wait, and the next plan is asked for after it.
      const auto start = std::chrono::steady_clock::now();
      std::vector<std::thread> reads;
      for (int i = 0; i < 4; ++i) {
        reads.emplace_back([&] {
          Read(*provider, "who", Eating("tofu"));
          EXPECT_LT(std::chrono::steady_clock::now() - start, 900ms);
        });
      }
      for (std::thread& read : reads) read.join();
      const auto changed = std::chrono::steady_clock::now();
      EXPECT_TRUE(provider->SetContext(Eating("paid")).ok());
      EXPECT_LT(std::chrono::steady_clock::now() - changed, 300ms);
      EXPECT_TRUE(Eventually([&] { return dropped.load(); }));
      EXPECT_EQ(Read(*provider, "who", Eating("paid")), SnackHeader("paid"));
      EXPECT_EQ(server.request_count(), 2);
    }
  }
}

// The same conformance: a timeout is for the whole answer.
TEST(Polling, HalfAnAnswerTimesOut) {
  TestServer server([](const Request&, int n, Reply& r) {
    if (n > 1) return r.Send(200, kPastry);
    r.Raw("HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n[");
    for (int i = 0; i < 100; ++i) {
      r.Wait(20ms);
      r.Raw(" ");
    }
  });
  ProviderOptions options = PollingOptions(server, 20ms);
  options.request_timeout = 200ms;
  options.wait_for_ready = 1s;
  const auto provider = Make(options);
  EXPECT_TRUE(provider->Init(User("ling")).ok());
}

// Conformance early-context-features: a flag read and a change of the context
// at the same time make one request between them.
TEST(Polling, AFlagReadDuringAContextChangeDoesNotAskTwice) {
  TestServer server([](const Request& request, int, Reply& r) {
    std::this_thread::sleep_for(5ms);
    r.Send(200, Body(json::array({Feature("1", "who", 1, "STRING",
                                          request.Header("x-featurehub"))})));
  });
  const auto provider = Make(
      PollingOptions(server, 60s, kServerKey, ConnectMode::kPassivePolling));
  ASSERT_TRUE(provider->Init(Eating("mango")).ok());
  for (int i = 0; i < 20; ++i) {
    const std::string snack = "tofu" + std::to_string(i);
    std::thread reader([&] {
      EXPECT_EQ(Read(*provider, "who", Eating(snack)), SnackHeader(snack));
    });
    EXPECT_TRUE(provider->SetContext(Eating(snack)).ok());
    reader.join();
    EXPECT_EQ(Read(*provider, "who", Eating(snack)), SnackHeader(snack));
    EXPECT_EQ(server.request_count(), i + 2);
  }
}

}  // namespace
}  // namespace featurehub::testing
