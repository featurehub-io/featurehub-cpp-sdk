#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "test/provider_util.h"

namespace featurehub::testing {
namespace {

using ::testing::ElementsAre;
using ::testing::HasSubstr;
using nlohmann::json;
using Reply = TestServer::Reply;

std::string Features(int version, const json& value) {
  return json::array({Feature("1", "kwong", version, "STRING", value)}).dump();
}

// Tests cannot wait 10 seconds for a connection not to be short.
void SetShortConnection(std::chrono::milliseconds threshold) {
  internal::Limits::Get().short_connection_ms = threshold.count();
}

TEST(Streaming, FollowsEvents) {
  TestServer server([](const Request&, int, Reply& r) {
    r.Stream();
    r.Event("ack", R"({"status":"discover"})");
    r.Event("features", Features(1, "pastry"), "1");
    r.Event("ack", "\"❤️\"");
    r.Wait(100ms);
    r.Event("feature", Feature("2", "ling", 1, "STRING", "หลิงหลิง").dump(), "2");
    r.Event("error", "abu");
    r.Event("config", "{}");
    r.Event("config", "[\"edge.stale\"]");
    r.Event("feature", Feature("1", "kwong", 2, "STRING", "juad").dump(), "3");
    r.Wait(50ms);
    r.Event("delete_feature", R"({"id":"2","key":"ling"})", "4");
    r.Hang();
  });
  ProviderOptions options = OptionsFor(server);
  options.headers = {{"x-gateway", "omu"}, {"Last-event-id", "evil"}};
  const auto provider = Make(options);
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(User("orm")).ok());
  EXPECT_EQ(Read(*provider, "kwong", User("orm")), "pastry");
  ASSERT_TRUE(Eventually([&] { return log.events().size() == 4; }));
  EXPECT_THAT(log.AtLeast(4), ElementsAre("READY", "CHANGED ling",
                                        "CHANGED kwong", "CHANGED ling"));
  EXPECT_EQ(Read(*provider, "kwong", User("orm")), "juad");
  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 1);
  EXPECT_EQ(requests[0].target,
            "/features/default/isaan/ling*orm?contextSha=0&sdk_version=2");
  EXPECT_EQ(requests[0].Header("x-gateway"), "omu");
  EXPECT_FALSE(requests[0].Has("last-event-id"));
  EXPECT_FALSE(requests[0].Has("x-featurehub"));
}

TEST(Streaming, AnEdgeUrlWithAQuery) {
  TestServer server([](const Request&, int, Reply& r) {
    r.Stream();
    r.Event("features", Features(1, "pastry"));
    r.Hang();
  });
  for (const char* const path : {"/edge?", "/edge/?"}) {
    ProviderOptions options = OptionsFor(server);
    options.edge_url += std::string(path) + "tenant=omu%26co&contextSha=x&b=tofu";
    ASSERT_TRUE(Make(options)->Init(User("ling")).ok());
    EXPECT_EQ(server.requests().back().target,
              "/edge/features/default/isaan/ling*orm?tenant=omu%26co&b=tofu&"
              "contextSha=0&sdk_version=2");
  }
  EXPECT_EQ(server.request_count(), 2);
}

TEST(Streaming, TheEdgeUrlsEscapesAreSentAsTheyAre) {
  TestServer server([](const Request&, int, Reply& r) {
    r.Stream();
    r.Event("features", Features(1, "pastry"));
    r.Hang();
  });
  ProviderOptions options = OptionsFor(server);
  options.edge_url += std::string("/edge/?") + kEscapes;
  ASSERT_TRUE(Make(options)->Init(User("ling")).ok());
  EXPECT_EQ(server.requests().at(0).target,
            std::string("/edge/features/default/isaan/ling*orm?") + kEscapes +
                "&contextSha=0&sdk_version=2");
}

TEST(Streaming, QuietConnectionsAreNotFailures) {
  SetShortConnection(30ms);
  TestServer server([](const Request&, int n, Reply& r) {
    r.Stream();
    if (n == 1) r.Event("features", Features(1, "pastry"), "7");
    r.Wait(50ms);
    r.Event("bye", R"({"status":"closed"})");
  });
  ProviderOptions options = OptionsFor(server);
  options.reconnect_policy.max_attempts = 2;
  const auto provider = Make(options);
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(User("orm")).ok());
  ASSERT_TRUE(Eventually([&] { return server.request_count() >= 6; }));
  EXPECT_THAT(log.AtLeast(1), ElementsAre("READY"));
  EXPECT_EQ(Read(*provider, "kwong", User("orm")), "pastry");
  const auto requests = server.requests();
  EXPECT_FALSE(requests[0].Has("last-event-id"));
  for (int i = 1; i < 6; ++i) {
    EXPECT_EQ(requests[i].Header("last-event-id"), "7") << i;
    EXPECT_LT(requests[i].at - requests[i - 1].at, 1s);  // no backoff
  }
}

TEST(Streaming, ForgetsTheIdAfterAnEventItCannotRead) {
  TestServer server([](const Request&, int n, Reply& r) {
    r.Stream();
    if (n == 1) {
      r.Event("features", Features(1, "uni"), "1");
      r.Event("feature", R"({"id":"1","key":"kwo)", "2");
      r.Event("feature", Feature("3", "fiona", 1, "STRING", "x").dump(), "3");
    } else if (n == 2) {
      r.Event("features", Features(2, "tofu"), "4");
    } else {
      r.Hang();
    }
  });
  const auto provider = Make(OptionsFor(server));
  ASSERT_TRUE(provider->Init(User("orm")).ok());
  ASSERT_TRUE(Eventually([&] { return server.request_count() == 3; }));
  EXPECT_FALSE(server.requests()[1].Has("last-event-id"));
  EXPECT_EQ(server.requests()[2].Header("last-event-id"), "4");
}

TEST(Streaming, WhichEventsAreUnreadable) {
  struct Case {
    std::string event;
    std::string id;  // sent when reconnecting
  };
  for (const Case& c : std::vector<Case>{
           {"event: feature\ndata:\nid: 2\n\n", ""},
           {"event: feature\ndata: [1]\nid: 2\n\n", ""},
           {"event: delete_feature\ndata: \"fiona\"\nid: 2\n\n", ""},
           {"event: features\ndata: {}\nid: 2\n\n", ""},
           // Read, but not a valid feature: skipped as usual.
           {"event: feature\ndata: {\"key\":\"fiona\"}\nid: 2\n\n", "2"},
           {"event: delete_feature\ndata: {}\nid: 2\n\n", "2"},
           {"event: features\ndata: [{\"key\":\"fiona\"}]\nid: 2\n\n", "2"},
           {"event: ack\ndata: {cut\nid: 2\n\n", "2"},
           // Without a data line there is no event, only its id.
           {"event: features\nid: 2\n\n", "2"},
       }) {
    TestServer server([&c](const Request&, int n, Reply& r) {
      r.Stream();
      if (n > 1) return r.Hang();
      r.Event("features", Features(1, "uni"), "1");
      r.Raw(c.event);
    });
    const auto provider = Make(OptionsFor(server));
    ASSERT_TRUE(provider->Init(User("orm")).ok());
    ASSERT_TRUE(Eventually([&] { return server.request_count() == 2; }));
    EXPECT_EQ(server.requests()[1].Header("last-event-id"), c.id) << c.event;
  }
}

// Conformance new-context-single-update: until the new context's full set, an
// event id would tell Edge that everything up to it is held.
TEST(Streaming, NoEventIdBeforeANewContextsFullSet) {
  for (const char* const event : {"feature", "delete_feature", "ack"}) {
    TestServer server([event](const Request&, int n, Reply& r) {
      r.Stream();
      if (n == 2) return r.Event(event, Features(2, "uni"), "7");
      r.Event("features", Features(1, "pastry"), "1");
      (void)r.WaitForDrop();
    });
    const auto provider = Make(OptionsFor(server, kServerKey));
    ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
    EXPECT_EQ(Read(*provider, "kwong", Eating("mango")), "pastry");
    const auto requests = server.requests();
    ASSERT_EQ(requests.size(), 3);
    EXPECT_FALSE(requests[2].Has("last-event-id")) << event;
  }
}

TEST(Streaming, ShortConnectionsBackOffAndStop) {
  std::atomic<int> warnings{0};
  TestServer server([](const Request&, int n, Reply& r) {
    r.Stream();
    r.Event("features", Features(n, "pastry"), "1");
    r.Event("bye", "{}");
  });
  ProviderOptions options = OptionsFor(server);
  options.reconnect_policy.max_attempts = 4;
  options.log = [&warnings](LogLevel level, std::string_view message) {
    if (level == LogLevel::kWarning &&
        message.find("event streams early") != std::string_view::npos) {
      ++warnings;
    }
  };
  const auto provider = Make(options);
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(User("orm")).ok());
  ASSERT_TRUE(Eventually([&] { return provider->connection_failed(); }));
  const auto r = server.requests();
  ASSERT_EQ(r.size(), 4);
  EXPECT_GE(r[1].at - r[0].at, 95ms);
  EXPECT_GE(r[2].at - r[1].at, 195ms);
  EXPECT_GE(r[3].at - r[2].at, 395ms);
  EXPECT_EQ(warnings, 1);
  EXPECT_TRUE(Eventually([&] { return log.events().back() == "STALE"; }));
  EXPECT_EQ(Read(*provider, "kwong", User("orm")), "pastry");
}

TEST(Streaming, AttemptsResetOnlyWhenTheConnectionWorks) {
  SetShortConnection(20ms);
  // Opens and drops, with an ack on every other connection.
  TestServer working([](const Request&, int n, Reply& r) {
    r.Stream();
    if (n == 1) r.Event("features", Features(1, "pastry"));
    if (n % 2 == 0) r.Event("ack", "{}");
    r.Wait(40ms);
  });
  ProviderOptions options = OptionsFor(working);
  options.reconnect_policy.max_attempts = 3;
  options.reconnect_policy.multiplier = 1;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(User("orm")).ok());
  EXPECT_TRUE(Eventually([&] { return working.request_count() >= 8; }));
  EXPECT_FALSE(provider->connection_failed());

  TestServer dropping([](const Request&, int, Reply& r) {
    r.Stream();
    r.Wait(40ms);
  });
  options.edge_url = dropping.url();
  const auto stopped = Make(options);
  EXPECT_FALSE(stopped->Init(User("orm")).ok());
  EXPECT_TRUE(stopped->connection_failed());
  EXPECT_EQ(dropping.request_count(), 3);
}

TEST(Streaming, Statuses) {
  for (const int status : {400, 404, 429}) {
    TestServer server(
        [status](const Request&, int, Reply& r) { r.Send(status); });
    const auto provider = Make(OptionsFor(server));
    EventLog log(*provider);
    EXPECT_FALSE(provider->Init(User("orm")).ok());
    EXPECT_THAT(log.AtLeast(1), ElementsAre("ERROR PROVIDER_FATAL"));
    EXPECT_EQ(server.request_count(), 1);
  }
  for (const int status : {302, 500, 503}) {
    TestServer server([status](const Request&, int n, Reply& r) {
      if (n < 3) return r.Send(status);
      r.Stream();
      r.Event("features", Features(1, "pastry"));
      r.Hang();
    });
    const auto provider = Make(OptionsFor(server));
    EXPECT_TRUE(provider->Init(User("orm")).ok()) << status;
    EXPECT_EQ(server.request_count(), 3);
  }
}

TEST(Streaming, APolicyThatRefusesAStatusStops) {
  TestServer server([](const Request&, int, Reply& r) { r.Send(503); });
  ProviderOptions options = OptionsFor(server);
  options.reconnect_policy.should_retry_status = [](int s) { return s != 503; };
  const auto provider = Make(options);
  EXPECT_FALSE(provider->Init(User("orm")).ok());
  EXPECT_TRUE(provider->connection_failed());
}

TEST(Streaming, OnlyAnEventStreamIsOne) {
  TestServer server([](const Request&, int n, Reply& r) {
    r.Stream(n < 3 ? "text/html" : "");  // none is taken as one
    r.Event("features", Features(n, std::to_string(n)));
    r.Hang();
  });
  const auto provider = Make(OptionsFor(server));
  ASSERT_TRUE(provider->Init(User("orm")).ok());
  EXPECT_EQ(Read(*provider, "kwong", User("orm")), "3");
  const auto r = server.requests();
  EXPECT_GE(r[2].at - r[1].at, 195ms);  // it backs off
}

TEST(Streaming, AStaleEnvironment) {
  for (const char* const data :
       {R"({"edge.stale":true})", R"({"edge.stale":false})", R"({"edge.stale":null})"}) {
    TestServer server([data](const Request&, int, Reply& r) {
      r.Stream();
      r.Event("features", Features(1, "pastry"));
      r.Event("config", data);
      r.Hang();
    });
    const auto provider = Make(OptionsFor(server));
    EventLog log(*provider);
    ASSERT_TRUE(provider->Init(User("orm")).ok());
    ASSERT_TRUE(Eventually([&] { return log.events().size() == 2; }));
    std::this_thread::sleep_for(150ms);
    EXPECT_THAT(log.AtLeast(2), ElementsAre("READY", "STALE"));
    EXPECT_TRUE(provider->environment_stale());
    EXPECT_EQ(server.request_count(), 1);
    EXPECT_EQ(Read(*provider, "kwong", User("orm")), "pastry");
  }
}

TEST(Streaming, AFailureEvent) {
  TestServer server([](const Request&, int, Reply& r) {
    r.Stream();
    r.Event("failure", "{}");
    r.Hang();
  });
  const auto provider = Make(OptionsFor(server));
  EXPECT_FALSE(provider->Init(User("orm")).ok());
  EXPECT_TRUE(provider->connection_failed());
}

TEST(Streaming, ServerEvaluatedContexts) {
  TestServer server([](const Request& request, int n, Reply& r) {
    r.Stream();
    r.Event("features", Features(1, request.Header("x-featurehub")), "uni");
    if (n != 2) r.Hang();  // the second is dropped
  });
  const auto provider = Make(OptionsFor(server, kServerKey));
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  EXPECT_EQ(Read(*provider, "kwong", Eating("char-siu")), SnackHeader("char-siu"));
  EXPECT_EQ(Read(*provider, "kwong", Eating("mango")), SnackHeader("mango"));
  ASSERT_TRUE(Eventually([&] { return server.request_count() == 3; }));
  const auto requests = server.requests();
  EXPECT_EQ(requests[0].Header("x-featurehub"), SnackHeader("char-siu"));
  EXPECT_THAT(requests[1].target, HasSubstr("?contextSha="));
  EXPECT_NE(requests[0].target, requests[1].target);
  EXPECT_FALSE(requests[1].Has("last-event-id"));  // it was another context's
  EXPECT_EQ(requests[2].Header("x-featurehub"), SnackHeader("mango"));
  EXPECT_EQ(requests[2].Header("last-event-id"), "uni");
  EXPECT_FALSE(provider->connection_failed());
}

TEST(Streaming, AContextChangeDoesNotWaitOutABackoff) {
  TestServer server([](const Request& request, int n, Reply& r) {
    r.Stream();
    r.Event("features", Features(1, request.Header("x-featurehub")));
    if (n > 1) r.Hang();
  });
  ProviderOptions options = OptionsFor(server, kServerKey);
  options.reconnect_policy.network_delay = 60s;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(Read(*provider, "kwong", Eating("mango")), SnackHeader("mango"));
}

TEST(Streaming, ASilentStreamIsReconnected) {
  TestServer server([](const Request&, int n, Reply& r) {
    r.Stream();
    if (n == 1) r.Event("features", Features(1, "pastry"), "1");
    r.Hang();
  });
  ProviderOptions options = OptionsFor(server);
  options.read_timeout = 100ms;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(User("orm")).ok());
  EXPECT_TRUE(Eventually([&] { return server.request_count() >= 2; }));
}

TEST(Streaming, AServerThatNeverAnswersIsReconnected) {
  TestServer server([](const Request&, int n, Reply& r) {
    if (n == 1) return r.Hang();
    r.Stream();
    r.Event("features", Features(1, "pastry"));
    r.Hang();
  });
  ProviderOptions options = OptionsFor(server);
  options.connect_timeout = 100ms;
  EXPECT_TRUE(Make(options)->Init(User("orm")).ok());
}

TEST(Streaming, MinimumDelays) {
  TestServer server([](const Request&, int n, Reply& r) {
    r.Stream();
    if (n == 3) r.Raw("retry: 1\n");
    r.Event("features", Features(n, "pastry"));
  });
  ProviderOptions options = OptionsFor(server);
  options.reconnect_policy.network_delay = 0ms;
  options.reconnect_policy.multiplier = 1;
  options.reconnect_policy.jitter = 1;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(User("orm")).ok());
  ASSERT_TRUE(Eventually([&] { return server.request_count() >= 4; }));
  const auto r = server.requests();
  for (int i = 1; i < 4; ++i) EXPECT_GE(r[i].at - r[i - 1].at, 95ms);
}

}  // namespace
}  // namespace featurehub::testing
