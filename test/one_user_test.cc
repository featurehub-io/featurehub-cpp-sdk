#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "test/provider_util.h"

// A provider that sends its context is for one user, and refuses another
// (featurehub-protocol.yaml one_user_enforced, conformance
// another-user-refused and another-user-after-restart).
namespace featurehub::testing {
namespace {

using ::testing::HasSubstr;
using ::testing::Not;
using nlohmann::json;
using openfeature::ErrorCode;
using openfeature::EvaluationContext;

void Who(const Request& request, int, TestServer::Reply& r) {
  r.Send(200, Body(json::array({Feature("1", "who", 1, "STRING",
                                        request.Header("x-featurehub"))})));
}

EvaluationContext Anonymous() {
  return EvaluationContext::Builder().WithAttribute("snack", "mango").Build();
}

ErrorCode ErrorOf(FeatureHubProvider& provider, const EvaluationContext& ctx) {
  const auto details = *provider.GetStringEvaluation("who", "d", ctx);
  EXPECT_THAT(std::string(details->GetErrorMessage().value_or("")),
              Not(::testing::AnyOf(HasSubstr("sirilak"), HasSubstr("kornaphat"),
                                   HasSubstr("Sirilak"))));
  return details->GetErrorCode().value_or(ErrorCode::kGeneral);
}

void ExpectRefused(FeatureHubProvider& provider, const TestServer& server,
                   const EvaluationContext& other) {
  const int requests = server.request_count();
  EXPECT_EQ(ErrorOf(provider, other), ErrorCode::kInvalidContext);
  const absl::Status status = provider.SetContext(other);
  EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
  EXPECT_THAT(std::string(status.message()), HasSubstr("create a new one"));
  EXPECT_THAT(std::string(status.message()), Not(HasSubstr("sirilak")));
  EXPECT_THAT(std::string(status.message()), Not(HasSubstr("kornaphat")));
  EXPECT_TRUE(provider.IsReady());
  EXPECT_EQ(server.request_count(), requests);
}

TEST(OneUser, AnotherIsRefused) {
  TestServer server(Who);
  const auto provider = Make(PollingOptions(server, 60s, kServerKey));
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(User("sirilak")).ok());
  // Another, one in another case, a sign-out, and no attributes at all.
  for (const EvaluationContext& other :
       {User("kornaphat"), User("Sirilak"), User(""), Anonymous(),
        EvaluationContext::Builder().Build()}) {
    ExpectRefused(*provider, server, other);
    EXPECT_EQ(Read(*provider, "who", User("sirilak")), "userkey=sirilak");
  }
  EXPECT_FALSE(provider->Init(User("kornaphat")).ok());  // for another domain
  EXPECT_TRUE(provider->Init(EvaluationContext::Builder().Build()).ok());
  EXPECT_EQ(server.request_count(), 1);
  EXPECT_EQ(log.events(), std::vector<std::string>{"READY"});

  // That user's own attributes can change.
  const auto eating = EvaluationContext::Builder()
                          .WithTargetingKey("sirilak")
                          .WithAttribute("snack", "mango")
                          .Build();
  EXPECT_TRUE(provider->SetContext(eating).ok());
  EXPECT_EQ(Read(*provider, "who", eating), "snack=mango,userkey=sirilak");
}

// Conformance another-user-after-restart.
TEST(OneUser, IsStillTheOnlyOneAfterARestart) {
  const auto eating = EvaluationContext::Builder()
                          .WithTargetingKey("sirilak")
                          .WithAttribute("snack", "mango")
                          .Build();
  const std::vector<EvaluationContext> others = {
      User("kornaphat"), User(""), Anonymous(),
      EvaluationContext::Builder().Build()};
  for (const ConnectMode mode :
       {ConnectMode::kActivePolling, ConnectMode::kPassivePolling}) {
    // The user may have been known from the start, or from the first flag read.
    for (const EvaluationContext& first : {User("sirilak"), Anonymous()}) {
      TestServer server(Who);
      const ProviderOptions options =
          PollingOptions(server, 60s, kServerKey, mode);
      const auto provider = Make(options);
      ASSERT_TRUE(provider->Init(first).ok());
      EXPECT_EQ(Read(*provider, "who", User("sirilak")), "userkey=sirilak");

      for (int restarts = 0; restarts < 2; ++restarts) {
        ASSERT_TRUE(provider->Shutdown().ok());
        const int requests = server.request_count();
        for (const EvaluationContext& other : others) {
          EXPECT_EQ(ErrorOf(*provider, other), ErrorCode::kInvalidContext);
          EXPECT_EQ(provider->SetContext(other).code(),
                    absl::StatusCode::kInvalidArgument);
          const absl::Status status = provider->Init(other);
          EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
          EXPECT_THAT(std::string(status.message()),
                      Not(::testing::AnyOf(HasSubstr("sirilak"),
                                           HasSubstr("kornaphat"))));
          EXPECT_FALSE(provider->IsReady());
        }
        EXPECT_EQ(ErrorOf(*provider, User("sirilak")),
                  ErrorCode::kProviderNotReady);
        EXPECT_EQ(server.request_count(), requests);

        ASSERT_TRUE(provider->Init(User("sirilak")).ok());
        EXPECT_EQ(server.request_count(), requests + 1);
        for (const EvaluationContext& other : others) {
          ExpectRefused(*provider, server, other);
        }
        EXPECT_EQ(Read(*provider, "who", User("sirilak")), "userkey=sirilak");
        EXPECT_EQ(server.request_count(), requests + 1);
        EXPECT_TRUE(provider->SetContext(eating).ok());
        EXPECT_EQ(Read(*provider, "who", eating),
                  "snack=mango,userkey=sirilak");
      }

      const auto another = Make(options);
      ASSERT_TRUE(another->Init(User("kornaphat")).ok());
      EXPECT_EQ(Read(*another, "who", User("kornaphat")), "userkey=kornaphat");
    }
  }
}

// The same, when it is initialised again without having been shut down.
TEST(OneUser, IsStillTheOnlyOneAfterAFailedInit) {
  for (const auto interval : {0ms, 60'000ms}) {
    SCOPED_TRACE(interval.count());
    std::atomic<bool> down{true};
    TestServer server(
        [&down](const Request& request, int n, TestServer::Reply& r) {
          down ? r.Send(503) : Who(request, n, r);
        });
    ProviderOptions options = PollingOptions(server, interval, kServerKey);
    options.wait_for_ready = 200ms;
    const auto provider = Make(options);
    // Nobody is known yet, so this may be done again.
    ASSERT_FALSE(provider->Init(Anonymous()).ok());
    EXPECT_NE(provider->Init(Anonymous()).code(),
              absl::StatusCode::kInvalidArgument);
    EXPECT_EQ(ErrorOf(*provider, User("sirilak")),
              ErrorCode::kProviderNotReady);

    const int requests = server.request_count();
    for (const EvaluationContext& other : {Anonymous(), User("kornaphat")}) {
      EXPECT_EQ(provider->Init(other).code(),
                absl::StatusCode::kInvalidArgument);
    }
    EXPECT_EQ(server.request_count(), requests);

    // Its first request has the user's context, and is the only one.
    down = false;
    EXPECT_TRUE(provider->Init(User("sirilak")).ok());
    EXPECT_EQ(Read(*provider, "who", User("sirilak")), "userkey=sirilak");
    ASSERT_EQ(server.request_count(), requests + 1);
    EXPECT_EQ(server.requests().back().Header("x-featurehub"),
              "userkey=sirilak");
  }
}

// The connection made at first is kept, and is told of the context.
TEST(OneUser, CanBeGivenAfterAFailedInitWhenStreaming) {
  TestServer server([](const Request& request, int, TestServer::Reply& r) {
    r.Stream();
    const std::string who = request.Header("x-featurehub");
    if (who == "userkey=sirilak") {
      r.Event("features",
              json::array({Feature("1", "who", 1, "STRING", who)}).dump());
    }
    r.Hang();
  });
  ProviderOptions options = OptionsFor(server, kServerKey);
  options.wait_for_ready = 300ms;
  const auto provider = Make(options);
  ASSERT_FALSE(provider->Init(Anonymous()).ok());
  EXPECT_TRUE(provider->Init(User("sirilak")).ok());
  EXPECT_EQ(Read(*provider, "who", User("sirilak")), "userkey=sirilak");
  EXPECT_EQ(server.request_count(), 2);
}

TEST(OneUser, IsNobodyAfterARestartIfNoneWasEverGiven) {
  TestServer server(Who);
  const auto provider = Make(PollingOptions(server, 60s, kServerKey));
  ASSERT_TRUE(provider->Init(Anonymous()).ok());
  ASSERT_TRUE(provider->Shutdown().ok());
  ASSERT_TRUE(provider->Init(Anonymous()).ok());
  EXPECT_EQ(Read(*provider, "who", User("sirilak")), "userkey=sirilak");
  ExpectRefused(*provider, server, User("kornaphat"));
}

// Often only a global context is known then.
TEST(OneUser, IsTheFirstResolutionsIfInitialisedWithNone) {
  TestServer server(Who);
  const auto provider = Make(PollingOptions(server, 60s, kServerKey));
  ASSERT_TRUE(provider->Init(Anonymous()).ok());
  EXPECT_EQ(Read(*provider, "who", User("sirilak")), "userkey=sirilak");
  ExpectRefused(*provider, server, User("kornaphat"));
}

// Conformance already-running: registered for a second domain.
TEST(OneUser, IsTheSameWhenInitialisedWhileRunning) {
  // Nor is a passive poll made, though the interval has passed.
  for (const auto& [mode, interval] :
       {std::pair{ConnectMode::kActivePolling, 60'000ms},
        std::pair{ConnectMode::kPassivePolling, 50ms}}) {
    TestServer server(Who);
    const auto provider =
        Make(PollingOptions(server, interval, kServerKey, mode));
    ASSERT_TRUE(provider->Init(User("")).ok());
    std::this_thread::sleep_for(100ms);
    // Nobody is known yet, and this does not say who it is.
    EXPECT_TRUE(provider->Init(User("")).ok());
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(server.request_count(), 1);
    EXPECT_EQ(Read(*provider, "who", User("sirilak")), "userkey=sirilak");
    std::this_thread::sleep_for(100ms);

    const int requests = server.request_count();
    EXPECT_TRUE(provider->Init(User("")).ok());
    // A global context's attributes, which are not that user's.
    EXPECT_TRUE(provider->Init(Anonymous()).ok());
    EXPECT_EQ(provider->Init(User("kornaphat")).code(),
              absl::StatusCode::kInvalidArgument);
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(server.request_count(), requests);
    EXPECT_EQ(Read(*provider, "who", User("sirilak")), "userkey=sirilak");
    for (const Request& request : server.requests()) {
      EXPECT_THAT(request.Header("x-featurehub"), Not(HasSubstr("mango")));
    }
    EXPECT_EQ(ErrorOf(*provider, User("kornaphat")),
              ErrorCode::kInvalidContext);
  }
}

// The user's own plan can differ then: the next flag read asks for it.
TEST(OneUser, CanHaveAnotherPlanWhenInitialisedWhileRunning) {
  const auto with_plan = [](const char* user, const char* plan) {
    return EvaluationContext::Builder()
        .WithTargetingKey(user)
        .WithAttribute("plan", plan)
        .Build();
  };
  for (const char* const user : {"sirilak", ""}) {
    TestServer server(Who);
    const auto provider = Make(
        PollingOptions(server, 400ms, kServerKey, ConnectMode::kPassivePolling));
    ASSERT_TRUE(provider->Init(with_plan(user, "free")).ok());
    EXPECT_THAT(Read(*provider, "who", with_plan(user, "free")),
                HasSubstr("plan=free"));
    std::this_thread::sleep_for(500ms);
    EXPECT_TRUE(provider->Init(with_plan(user, "paid")).ok());
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(server.request_count(), 1);
    EXPECT_THAT(Read(*provider, "who", with_plan(user, "paid")),
                HasSubstr("plan=paid"));
    EXPECT_EQ(server.request_count(), 2);  // not a poll as well
  }
}

// So is one whose features came after its initialisation had timed out, and one
// with a client-evaluated key.
TEST(OneUser, IsTheSameWhenInitialisedAfterLateFeatures) {
  for (const char* const key : {kServerKey, kClientKey}) {
    for (const ConnectMode mode :
         {ConnectMode::kActivePolling, ConnectMode::kPassivePolling}) {
      TestServer server([](const Request& request, int n, TestServer::Reply& r) {
        std::this_thread::sleep_for(200ms);
        Who(request, n, r);
      });
      ProviderOptions options = PollingOptions(
          server, mode == ConnectMode::kPassivePolling ? 50ms : 60'000ms, key,
          mode);
      options.wait_for_ready = 50ms;
      const auto provider = Make(options);
      ASSERT_FALSE(provider->Init(User("sirilak")).ok());
      ASSERT_TRUE(Eventually([&] { return provider->IsReady(); }));
      std::this_thread::sleep_for(100ms);
      EXPECT_TRUE(provider->Init(User("")).ok());
      EXPECT_TRUE(provider->Init(User("sirilak")).ok());
      EXPECT_EQ(provider->Init(User("kornaphat")).ok(), key == kClientKey);
      std::this_thread::sleep_for(100ms);
      EXPECT_EQ(server.request_count(), 1);
    }
  }
}

// It is still running once updates have stopped for good.
TEST(OneUser, IsTheSameWhenInitialisedAfterUpdatesStop) {
  for (const int status : {236, 403}) {
    TestServer server([status](const Request& request, int n,
                               TestServer::Reply& r) {
      if (n == 1) return Who(request, n, r);
      r.Send(status, Body(json::array({Feature(
                         "1", "who", 1, "STRING", "userkey=sirilak")})));
    });
    const auto provider = Make(PollingOptions(server, 50ms, kServerKey));
    ASSERT_TRUE(provider->Init(User("sirilak")).ok());
    ASSERT_TRUE(Eventually([&] {
      return provider->connection_failed() || provider->environment_stale();
    }));
    const int requests = server.request_count();
    EXPECT_TRUE(provider->Init(User("")).ok());
    EXPECT_TRUE(provider->Init(User("sirilak")).ok());
    EXPECT_EQ(provider->Init(User("kornaphat")).code(),
              absl::StatusCode::kInvalidArgument);
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(server.request_count(), requests);
    EXPECT_EQ(Read(*provider, "who", User("sirilak")), "userkey=sirilak");
    EXPECT_EQ(ErrorOf(*provider, User("kornaphat")),
              ErrorCode::kInvalidContext);
  }
}

// Conformance user-known-before-initialisation: only a provider that has been
// initialised can know its user, so what is given before says nothing.
TEST(OneUser, IsNotKnownBeforeTheFirstInit) {
  TestServer server(Who);
  const auto provider = Make(PollingOptions(server, 60s, kServerKey));
  EXPECT_EQ(provider->SetContext(User("kornaphat")).code(),
            absl::StatusCode::kFailedPrecondition);
  EXPECT_EQ(ErrorOf(*provider, User("kornaphat")),
            ErrorCode::kProviderNotReady);
  EXPECT_EQ(server.request_count(), 0);
  ASSERT_TRUE(provider->Init(User("sirilak")).ok());
  EXPECT_EQ(Read(*provider, "who", User("sirilak")), "userkey=sirilak");
  EXPECT_EQ(ErrorOf(*provider, User("kornaphat")), ErrorCode::kInvalidContext);
}

TEST(OneUser, IsTheFirstResolutionsThoughNotReady) {
  std::atomic<bool> down{true};
  TestServer server([&down](const Request& request, int n, TestServer::Reply& r) {
    down ? r.Send(503) : Who(request, n, r);
  });
  ProviderOptions options = PollingOptions(server, 50ms, kServerKey);
  options.wait_for_ready = 100ms;
  const auto provider = Make(options);
  ASSERT_FALSE(provider->Init(EvaluationContext::Builder().Build()).ok());
  EXPECT_EQ(ErrorOf(*provider, User("sirilak")), ErrorCode::kProviderNotReady);
  EXPECT_EQ(ErrorOf(*provider, User("kornaphat")), ErrorCode::kInvalidContext);
  down = false;
  EXPECT_TRUE(Eventually([&] {
    return Read(*provider, "who", User("sirilak")) == "userkey=sirilak";
  }));
}

TEST(OneUser, AnAnonymousOneCannotSignIn) {
  TestServer server(Who);
  const auto provider = Make(PollingOptions(server, 60s, kServerKey));
  ASSERT_TRUE(provider->Init(Anonymous()).ok());
  EXPECT_EQ(Read(*provider, "who", Anonymous()), "snack=mango");
  ExpectRefused(*provider, server, User("sirilak"));
  EXPECT_NE(ErrorOf(*provider, User("")), ErrorCode::kInvalidContext);
}

TEST(OneUser, IsAlsoACustomTransportsThatIsSentTheContext) {
  struct Source : Transport {
    explicit Source(std::shared_ptr<FeatureRepository> r)
        : repository(std::move(r)) {}
    void Start() override { ContextChanged(); }
    void ContextChanged() override {
      repository->NotifyFeatures(json::array(
          {Feature("1", "who", 1, "STRING",
                   repository->CurrentContext().header)}));
    }
    void Close() override {}
    std::shared_ptr<FeatureRepository> repository;
  };
  ProviderOptions options;
  options.log = [](LogLevel, std::string_view) {};
  options.send_context = true;
  options.transport_factory = [](const TransportTarget& target) {
    return std::make_unique<Source>(target.repository);
  };
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(User("sirilak")).ok());
  EXPECT_EQ(ErrorOf(*provider, User("kornaphat")), ErrorCode::kInvalidContext);
  EXPECT_EQ(Read(*provider, "who", User("sirilak")), "userkey=sirilak");

  // There is no server-evaluated key, so started again it may be another's.
  ASSERT_TRUE(provider->Shutdown().ok());
  ASSERT_TRUE(provider->Init(User("kornaphat")).ok());
  EXPECT_EQ(Read(*provider, "who", User("kornaphat")), "userkey=kornaphat");
}

TEST(OneUser, DoesNotApplyToAClientEvaluatedKey) {
  TestServer server(Who);
  const auto provider = Make(PollingOptions(server, 60s, kClientKey));
  for (const char* const first : {"sirilak", "kornaphat", ""}) {
    ASSERT_TRUE(provider->Init(User(first)).ok());
    for (const char* const user : {"sirilak", "kornaphat", ""}) {
      const auto details =
          *provider->GetStringEvaluation("who", "d", User(user));
      EXPECT_FALSE(details->GetErrorCode()) << user;
      EXPECT_TRUE(provider->SetContext(User(user)).ok());
    }
    ASSERT_TRUE(provider->Shutdown().ok());
  }
}

// Keys are compared by byte: these two look the same.
TEST(OneUser, ComposedAndDecomposedKeysAreTwoUsers) {
  const std::string composed = "orm\xC3\xA9";
  const std::string decomposed = "orme\xCC\x81";
  TestServer server(Who);
  const auto provider = Make(PollingOptions(server, 60s, kServerKey));
  ASSERT_TRUE(provider->Init(User(composed)).ok());
  ExpectRefused(*provider, server, User(decomposed));
  EXPECT_THAT(std::string(provider->SetContext(User(decomposed)).message()),
              Not(HasSubstr("orm")));
  const auto details =
      *provider->GetStringEvaluation("who", "d", User(composed));
  EXPECT_FALSE(details->GetErrorCode());
}

}  // namespace
}  // namespace featurehub::testing
