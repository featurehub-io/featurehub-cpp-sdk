#include "featurehub/provider.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <utility>

#include "absl/strings/match.h"
#include "src/dispatcher.h"
#include "src/polling_transport.h"
#include "src/streaming_transport.h"
#include "test/provider_util.h"

namespace featurehub::testing {
namespace {

using ::testing::ElementsAre;
using ::testing::UnorderedElementsAre;
using nlohmann::json;
using openfeature::ErrorCode;
using openfeature::EvaluationContext;
using openfeature::OpenFeatureAPI;
using openfeature::Reason;
using openfeature::Value;

// A source of features the test drives itself.
struct FakeSource {
  std::shared_ptr<FeatureRepository> repository;
  std::atomic<int> context_changes{0};
  std::atomic<bool> closed{false};
  std::function<void(FakeSource&)> on_start;
  std::function<void(FakeSource&)> on_context;

  TransportFactory Factory() {
    return [this](const TransportTarget& target) {
      struct Fake : Transport {
        explicit Fake(FakeSource* s) : source(s) {}
        void Start() override {
          if (source->on_start) source->on_start(*source);
        }
        void ContextChanged() override {
          ++source->context_changes;
          if (source->on_context) source->on_context(*source);
        }
        void Close() override { source->closed = true; }
        FakeSource* source;
      };
      repository = target.repository;
      return std::make_unique<Fake>(this);
    };
  }
};

struct FixedInterceptor : ValueInterceptor {
  explicit FixedInterceptor(std::map<std::string, json> v, bool locked = true)
      : values(std::move(v)), override_locked(locked) {}
  std::optional<json> Intercept(const FeatureState& feature) override {
    const auto it = values.find(feature.key);
    return it == values.end() ? std::nullopt : std::optional(it->second);
  }
  bool AllowLockOverride() const override { return override_locked; }
  std::map<std::string, json> values;
  bool override_locked;
};

ProviderOptions FakeOptions(FakeSource& source) {
  ProviderOptions options;
  options.transport_factory = source.Factory();
  options.log = [](LogLevel, std::string_view) {};
  options.wait_for_ready = 300ms;
  return options;
}

// Resolves flags through OpenFeature, as an application does.
class ResolutionTest : public ::testing::Test {
 protected:
  void Start(json features,
             std::vector<std::shared_ptr<ValueInterceptor>> interceptors = {}) {
    source_.on_start = [features](FakeSource& s) {
      s.repository->NotifyFeatures(features);
    };
    ProviderOptions options = FakeOptions(source_);
    options.interceptors = std::move(interceptors);
    OpenFeatureAPI::GetInstance().SetProviderAndWait(Make(options));
    client_ = OpenFeatureAPI::GetInstance().GetClient();
    ASSERT_EQ(client_->GetProviderStatus(), openfeature::ProviderStatus::kReady);
  }
  ~ResolutionTest() override { OpenFeatureAPI::GetInstance().Shutdown(); }

  FakeSource source_;
  std::shared_ptr<openfeature::Client> client_;
};

TEST_F(ResolutionTest, EveryType) {
  Start(json::array({Feature("1", "on", 1, "BOOLEAN", true),
         Feature("2", "title", 1, "STRING", "กรณ์นภัส เศรษฐรัตนพงศ์"),
         Feature("3", "whole", 1, "NUMBER", 3.0),
         Feature("4", "fraction", 1, "NUMBER", 1.5),
         Feature("5", "big", 1, "NUMBER", 9007199254740993),
         Feature("6", "shop", 1, "JSON", R"({"name":"omu&co","cats":["uni",7,null]})"),
         Feature("7", "list", 1, "JSON", "[1]"),
         Feature("8", "broken", 1, "JSON", "{not json")}));
  EXPECT_TRUE(client_->GetBooleanValue("on", false));
  EXPECT_EQ(client_->GetStringValue("title", ""), "กรณ์นภัส เศรษฐรัตนพงศ์");
  EXPECT_EQ(client_->GetIntegerValue("whole", 0), 3);
  EXPECT_EQ(client_->GetIntegerValue("big", 0), 9007199254740993);
  EXPECT_EQ(client_->GetDoubleValue("whole", 0), 3.0);
  EXPECT_EQ(client_->GetDoubleValue("fraction", 0), 1.5);
  EXPECT_EQ(client_->GetObjectValue("shop", Value()),
            Value(std::map<std::string, Value>{
                {"name", Value("omu&co")},
                {"cats", Value(std::vector<Value>{Value("uni"), Value(7), Value()})}}));

  const auto fraction = client_->GetIntegerDetails("fraction", 28);
  EXPECT_EQ(fraction.GetValue(), 28);
  EXPECT_EQ(fraction.GetReason(), Reason::kError);
  EXPECT_EQ(fraction.GetErrorCode(), ErrorCode::kTypeMismatch);
  EXPECT_EQ(client_->GetObjectDetails("list", Value()).GetErrorCode(),
            ErrorCode::kTypeMismatch);
  EXPECT_EQ(client_->GetObjectDetails("broken", Value()).GetErrorCode(),
            ErrorCode::kParseError);
  EXPECT_EQ(client_->GetBooleanDetails("title", true).GetErrorCode(),
            ErrorCode::kTypeMismatch);
  EXPECT_EQ(client_->GetStringDetails("whole", "").GetErrorCode(),
            ErrorCode::kTypeMismatch);
  EXPECT_EQ(client_->GetStringDetails("chago", "").GetErrorCode(),
            ErrorCode::kFlagNotFound);
}

TEST_F(ResolutionTest, NoValue) {
  json by_strategy = Feature("2", "matched", 1, "STRING", "x");
  by_strategy["strategies"] = {{{"id", "ormkorn"}, {"percentage", 1000000}}};
  Start(json::array({Feature("1", "none", 1, "STRING", nullptr), by_strategy,
         Feature("3", "wrong", 1, "STRING", nullptr)}));
  auto details = client_->GetStringDetails("none", "always wonder");
  EXPECT_EQ(details.GetValue(), "always wonder");
  EXPECT_EQ(details.GetReason(), Reason::kDisabled);
  EXPECT_FALSE(details.GetVariant());
  EXPECT_FALSE(details.GetErrorCode());
  details = client_->GetStringDetails("matched", "always wonder", User("orm"));
  EXPECT_EQ(details.GetValue(), "always wonder");
  EXPECT_EQ(details.GetReason(), Reason::kDisabled);
  EXPECT_EQ(details.GetVariant(), "ormkorn");
  EXPECT_EQ(client_->GetBooleanDetails("wrong", false).GetErrorCode(),
            ErrorCode::kTypeMismatch);
}

TEST_F(ResolutionTest, ReasonsAndVariants) {
  json local = Feature("1", "fruit", 1, "STRING", "plain");
  local["strategies"] = {
      {{"id", "chago"},
       {"value", "mango"},
       {"attributes",
        {{{"conditional", "NOT_EQUALS"},
          {"fieldName", "country"},
          {"values", {"thailand"}},
          {"type", "STRING"}}}}},
      {{"id", "omu-co"}, {"value", "durian"}, {"percentage", 1000000}}};
  json server = Feature("2", "served", 1, "STRING", "durian");
  server["v"] = "omu-co";
  Start({local, server});

  const auto in = [](const char* user, const char* country) {
    return EvaluationContext::Builder()
        .WithTargetingKey(user)
        .WithAttribute("country", country)
        .Build();
  };
  auto details = client_->GetStringDetails("fruit", "", in("lingling", "thailand"));
  EXPECT_EQ(details.GetValue(), "durian");
  EXPECT_EQ(details.GetReason(), Reason::kSplit);
  EXPECT_EQ(details.GetVariant(), "omu-co");
  details = client_->GetStringDetails("fruit", "", in("orm", "new_zealand"));
  EXPECT_EQ(details.GetValue(), "mango");
  EXPECT_EQ(details.GetReason(), Reason::kTargetingMatch);
  EXPECT_EQ(details.GetVariant(), "chago");
  details = client_->GetStringDetails("fruit", "");
  EXPECT_EQ(details.GetValue(), "plain");
  EXPECT_EQ(details.GetReason(), Reason::kStatic);
  EXPECT_FALSE(details.GetVariant());
  details = client_->GetStringDetails("served", "");
  EXPECT_EQ(details.GetReason(), Reason::kTargetingMatch);
  EXPECT_EQ(details.GetVariant(), "omu-co");
}

TEST_F(ResolutionTest, Metadata) {
  json feature = Feature("1", "kwong", 4, "STRING", "pastry");
  feature["fp"] = {{"shop", "omu&co"}, {"featureVersion", "99"}};
  Start(json::array({feature}));
  const openfeature::FlagMetadata metadata = {};
  auto data = client_->GetStringDetails("kwong", "").GetFlagMetadata().data;
  EXPECT_EQ(data.size(), 3);
  EXPECT_EQ(std::get<std::string>(data["shop"]), "omu&co");
  EXPECT_EQ(std::get<int64_t>(data["featureVersion"]), 4);
  EXPECT_EQ(std::get<std::string>(data["featureType"]), "STRING");
  // A mismatch still has it; a flag that does not exist has none.
  EXPECT_EQ(client_->GetBooleanDetails("kwong", false).GetFlagMetadata().data.size(), 3);
  EXPECT_TRUE(client_->GetStringDetails("abu", "").GetFlagMetadata().data.empty());
}

TEST_F(ResolutionTest, Interceptors) {
  json locked = Feature("4", "locked", 1, "STRING", "held");
  locked["l"] = true;
  Start(json::array({Feature("1", "on", 1, "BOOLEAN", false),
         Feature("2", "count", 1, "NUMBER", 1),
         Feature("3", "shop", 1, "JSON", "{}"), locked,
         Feature("5", "title", 1, "STRING", "x")}),
        {std::make_shared<FixedInterceptor>(
             std::map<std::string, json>{{"locked", "no"}}, false),
         std::make_shared<FixedInterceptor>(std::map<std::string, json>{
             {"on", "true"},
             {"count", "7"},
             {"shop", {{"a", 1}}},
             {"title", nullptr},
             {"unknown", "kwong pastry"}}),
         std::make_shared<FixedInterceptor>(
             std::map<std::string, json>{{"count", "8"}})});
  const auto on = client_->GetBooleanDetails("on", false);
  EXPECT_TRUE(on.GetValue());
  EXPECT_EQ(on.GetReason(), Reason::kStatic);
  EXPECT_EQ(client_->GetIntegerValue("count", 0), 7);
  EXPECT_TRUE(client_->GetObjectValue("shop", Value()).IsStructure());
  EXPECT_EQ(client_->GetStringValue("locked", ""), "held");
  EXPECT_EQ(client_->GetStringDetails("title", "d").GetReason(), Reason::kDisabled);
  EXPECT_EQ(client_->GetStringDetails("unknown", "always wonder").GetErrorCode(),
            ErrorCode::kFlagNotFound);
}

TEST_F(ResolutionTest, AnInterceptorThatThrows) {
  struct Throws : ValueInterceptor {
    std::optional<json> Intercept(const FeatureState&) override {
      throw std::runtime_error("keep silent");
    }
  };
  Start(json::array({Feature("1", "on", 1, "BOOLEAN", true)}), {std::make_shared<Throws>()});
  const auto details = client_->GetBooleanDetails("on", false);
  EXPECT_FALSE(details.GetValue());
  EXPECT_EQ(details.GetErrorCode(), ErrorCode::kGeneral);
}

TEST_F(ResolutionTest, AnInvalidContext) {
  Start(json::array({Feature("1", "on", 1, "BOOLEAN", true)}));
  const auto details = client_->GetBooleanDetails(
      "on", false,
      EvaluationContext::Builder()
          .WithAttribute("shop", Value(std::map<std::string, Value>{}))
          .Build());
  EXPECT_EQ(details.GetErrorCode(), ErrorCode::kInvalidContext);
}

// Only an absent attribute is taken to be the current time.
TEST(Provider, AnEmptyListIsNotTheCurrentTime) {
  json features = json::array();
  for (const char* const type : {"DATE", "DATETIME"}) {
    json feature = Feature(type, type, 1, "STRING", "keep silent");
    feature["strategies"] = {
        {{"id", "s"},
         {"value", "mango"},
         {"attributes",
          {{{"conditional", "GREATER"},
            {"fieldName", "fwend"},
            {"type", type},
            {"values", {type == std::string("DATE") ? "2002-05-27"
                                                    : "2002-05-27T00:00:00Z"}}}}}}};
    features.push_back(feature);
  }
  TestServer server([&](const Request&, int, TestServer::Reply& r) {
    r.Send(200, Body(features));
  });
  const auto provider = Make(PollingOptions(server, 0ms));
  ASSERT_TRUE(provider->Init(User("orm")).ok());
  const std::vector<std::any> empty_lists = {
      std::vector<std::string>{}, std::vector<std::any>{},
      std::vector<std::any>{std::any()}, std::vector<openfeature::Value>{},
      openfeature::Value(std::vector<openfeature::Value>{})};
  for (const char* const type : {"DATE", "DATETIME"}) {
    EXPECT_EQ(Read(*provider, type, User("orm")), "mango");
    for (size_t i = 0; i < empty_lists.size(); ++i) {
      const auto context = openfeature::EvaluationContext::Builder()
                               .WithTargetingKey("orm")
                               .WithAttribute("fwend", empty_lists[i])
                               .Build();
      EXPECT_EQ(Read(*provider, type, context), "keep silent") << type << i;
    }
  }
}

TEST(Provider, LateFeatures) {
  FakeSource source;
  const auto provider = Make(FakeOptions(source));
  EventLog log(*provider);
  EXPECT_EQ((*provider->GetStringEvaluation("f", "d", User("x")))->GetErrorCode(),
            ErrorCode::kProviderNotReady);
  auto& api = OpenFeatureAPI::GetInstance();
  api.SetProviderAndWait(provider);
  EXPECT_THAT(log.AtLeast(1), ElementsAre("ERROR GENERAL"));
  EXPECT_FALSE(provider->IsReady());
  const auto client = api.GetClient();
  EXPECT_EQ(client->GetStringDetails("kwong", "d").GetErrorCode(),
            ErrorCode::kProviderNotReady);
  // OpenFeature still asks the provider, though it keeps the ERROR status.
  source.repository->NotifyFeatures(json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
  EXPECT_THAT(log.AtLeast(2), ElementsAre("ERROR GENERAL", "READY"));
  EXPECT_TRUE(provider->IsReady());
  EXPECT_EQ(client->GetStringValue("kwong", "d"), "pastry");
  api.Shutdown();
  EXPECT_TRUE(source.closed);
  EXPECT_FALSE(provider->IsReady());
}

TEST(Provider, CanBeRegisteredAgain) {
  FakeSource source;
  source.on_start = [](FakeSource& s) {
    s.repository->NotifyFeatures(json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
  };
  const auto provider = Make(FakeOptions(source));
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(provider->Init(User("ling")).ok());
    EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
    ASSERT_TRUE(provider->Shutdown().ok());
    ASSERT_TRUE(provider->Shutdown().ok());
    EXPECT_EQ(Read(*provider, "kwong", User("ling")), "always wonder");
  }
}

TEST(Provider, TwoDomainsShareOneConnection) {
  std::atomic<int> starts{0};
  FakeSource source;
  source.on_start = [&starts](FakeSource& s) {
    ++starts;
    s.repository->NotifyFeatures(json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
  };
  const auto provider = Make(FakeOptions(source));
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back(
        [&provider] { EXPECT_TRUE(provider->Init(User("ling")).ok()); });
  }
  for (std::thread& thread : threads) thread.join();
  EXPECT_EQ(starts, 1);
}

TEST(Provider, ShuttingDownWhileWaiting) {
  FakeSource source;
  ProviderOptions options = FakeOptions(source);
  options.wait_for_ready = 30s;
  options.send_context = true;
  source.on_start = [](FakeSource& s) {
    s.repository->NotifyFeatures(json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
  };
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  std::thread reader([&provider] {
    EXPECT_EQ(Read(*provider, "kwong", Eating("mango")), "always wonder");
  });
  ASSERT_TRUE(Eventually([&] { return source.context_changes == 1; }));
  const auto start = std::chrono::steady_clock::now();
  ASSERT_TRUE(provider->Shutdown().ok());
  reader.join();
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
}

// The transport may already have asked for the features of the context before.
TEST(Provider, AContextChangeWhileTheTransportStarts) {
  FakeSource source;
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  options.wait_for_ready = 2s;
  std::shared_ptr<FeatureHubProvider> provider;
  std::thread setter;
  source.on_start = [&](FakeSource& s) {
    setter = std::thread(
        [&] { EXPECT_TRUE(provider->SetContext(Eating("mango")).ok()); });
    EXPECT_TRUE(Eventually([&] {
      return s.repository->CurrentContext().header == SnackHeader("mango");
    }));
    std::this_thread::sleep_for(50ms);  // it has looked for the transport
  };
  source.on_context = [](FakeSource& s) {
    s.repository->NotifyFeatures(
        json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
  };
  provider = Make(options);
  EXPECT_TRUE(provider->Init(Eating("char-siu")).ok());
  setter.join();
  EXPECT_EQ(source.context_changes, 1);
}

// Init has its features, but the context changes before it returns.
TEST(Provider, AContextChangeWhileInitReturns) {
  for (int i = 0; i < 100; ++i) {
    FakeSource source;
    ProviderOptions options = FakeOptions(source);
    options.send_context = true;
    options.wait_for_ready = 5s;
    const json features =
        json::array({Feature("1", "kwong", 1, "STRING", "pastry")});
    std::atomic<bool> starting{true};
    std::shared_ptr<FeatureHubProvider> provider;
    std::thread setter;
    source.on_start = [&](FakeSource& s) {
      setter = std::thread([&] {
        while (starting) std::this_thread::yield();
        std::this_thread::sleep_for(1ms);  // Init is waiting
        s.repository->NotifyFeatures(features);
        EXPECT_TRUE(provider->SetContext(Eating("mango")).ok());
      });
      starting = false;
    };
    source.on_context = [&](FakeSource& s) {
      std::this_thread::sleep_for(2ms);
      s.repository->NotifyFeatures(features);
    };
    provider = Make(options);
    EventLog log(*provider);
    const absl::Status status = provider->Init(Eating("char-siu"));
    setter.join();
    ASSERT_TRUE(status.ok()) << status << ", try " << i;
    ASSERT_EQ(log.events().at(0), "READY");
  }
}

// The first context's features arrive, the context changes at once, and then
// the source stops for good.
TEST(Provider, StoppingAfterAContextChangeKeepsWhichFeaturesAreHeld) {
  FakeSource source;
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  source.on_start = [](FakeSource& s) {
    s.repository->NotifyFeatures(
        json::array({Feature("1", "who", 1, "STRING", "char-siu")}));
  };
  source.on_context = [](FakeSource& s) { s.repository->NotifyFailure("juad"); };
  const auto provider = Make(options);
  bool changed = false;
  provider->AddEventListener([&](const ProviderEvent&) {
    if (changed) return;
    changed = true;
    EXPECT_FALSE(provider->SetContext(Eating("mango")).ok());
  });
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  ASSERT_TRUE(changed);
  EXPECT_EQ(Read(*provider, "who", Eating("mango")), "always wonder");
  EXPECT_EQ(Read(*provider, "who", Eating("char-siu")), "char-siu");
}

// FeatureHub rejects the provider, and a store then has features.
TEST(Provider, FeaturesAfterARejectionDoNotMakeItReady) {
  FakeSource source;
  source.on_start = [](FakeSource& s) {
    s.repository->NotifyFailure("juad");
    s.repository->NotifyFeatures(
        json::array({Feature("1", "kwong", 1, "STRING", "pastry")}),
        FeatureSource::kStore);
  };
  const auto provider = Make(FakeOptions(source));
  EventLog log(*provider);
  EXPECT_FALSE(provider->Init(User("ling")).ok());
  EXPECT_THAT(log.AtLeast(1), ElementsAre("ERROR PROVIDER_FATAL"));
}

TEST(Provider, ShuttingDownFromAListener) {
  TestServer server([](const Request&, int n, TestServer::Reply& r) {
    r.Send(200, Body(json::array({Feature("1", "kwong", n, "NUMBER", n)})));
  });
  auto provider = Make(PollingOptions(server, 20ms));
  std::atomic<bool> done{false};
  provider->AddEventListener([&](const ProviderEvent& event) {
    if (event.type == ProviderEventType::kConfigurationChanged && !done) {
      EXPECT_TRUE(provider->Shutdown().ok());
      done = true;
    }
  });
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_TRUE(Eventually([&] { return done.load(); }));
}

TEST(Provider, StartedByManyThreadsHasOneConnection) {
  for (const bool streaming : {true, false}) {
    SCOPED_TRACE(streaming ? "streaming" : "polling");
    TestServer server([&](const Request&, int, TestServer::Reply& r) {
      const json features =
          json::array({Feature("1", "kwong", 1, "STRING", "pastry")});
      if (!streaming) return r.Send(200, Body(features));
      r.Stream();
      r.Event("features", features.dump());
      r.Hang();
    });
    ProviderOptions options =
        streaming ? OptionsFor(server) : PollingOptions(server, 60s);
    const auto provider = Make(options);
    std::vector<std::thread> threads;
    for (int i = 0; i < 20; ++i) {
      threads.emplace_back(
          [&] { EXPECT_TRUE(provider->Init(User("ling")).ok()); });
    }
    for (std::thread& thread : threads) thread.join();
    EXPECT_EQ(server.request_count(), 1);
    EXPECT_TRUE(provider->Shutdown().ok());
    EXPECT_EQ(Read(*provider, "kwong", User("orm")), "always wonder");
    (void)provider->SetContext(User("orm"));
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(server.request_count(), 1);
  }
}

TEST(Provider, ClosingEndsAWaitingRetry) {
  for (const bool streaming : {true, false}) {
    TestServer server(
        [](const Request&, int, TestServer::Reply& r) { r.Send(503); });
    // Both try again after 100ms.
    ProviderOptions options =
        streaming ? OptionsFor(server) : PollingOptions(server, 100ms);
    options.wait_for_ready = 20ms;
    const auto provider = Make(options);
    EXPECT_FALSE(provider->Init(User("ling")).ok());
    ASSERT_TRUE(Eventually([&] { return server.request_count() == 1; }));
    EXPECT_TRUE(provider->Shutdown().ok());
    const int before = server.request_count();
    std::this_thread::sleep_for(300ms);
    EXPECT_EQ(server.request_count(), before);
  }
}

// Edge may send nothing for minutes. Closing must not wait for it to.
TEST(Provider, ClosingDoesNotWaitForAQuietServer) {
  enum class Quiet { kNoAnswer, kAfterFeatures, kInsideAnEvent, kPoll };
  for (const Quiet quiet : {Quiet::kNoAnswer, Quiet::kAfterFeatures,
                            Quiet::kInsideAnEvent, Quiet::kPoll}) {
    for (const bool destroy : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "quiet " << static_cast<int>(quiet)
                                      << (destroy ? " destroyed" : " shut down"));
      std::atomic<bool> waiting{false};
      std::atomic<bool> dropped{false};
      TestServer server([&](const Request&, int n, TestServer::Reply& r) {
        const json features =
            json::array({Feature("1", "kwong", 1, "STRING", "pastry")});
        if (quiet == Quiet::kPoll && n == 1) return r.Send(200, Body(features));
        if (quiet == Quiet::kAfterFeatures || quiet == Quiet::kInsideAnEvent) {
          r.Stream();
          r.Event("features", features.dump());
          if (quiet == Quiet::kInsideAnEvent) r.Raw("event: feature\ndata: {");
        }
        waiting = true;
        dropped = r.WaitForDrop();
      });
      ProviderOptions options = quiet == Quiet::kPoll
                                    ? PollingOptions(server, 20ms)
                                    : OptionsFor(server);
      if (quiet == Quiet::kNoAnswer) options.wait_for_ready = 20ms;
      // The reading thread's transport has a copy of this until it ends.
      auto token = std::make_shared<int>(0);
      const std::weak_ptr<int> in_use = token;
      options.log = [token](LogLevel, std::string_view) {};
      token.reset();
      auto provider = Make(std::move(options));
      options = ProviderOptions();
      EXPECT_EQ(provider->Init(User("ling")).ok(), quiet != Quiet::kNoAnswer);
      ASSERT_TRUE(Eventually([&] { return waiting.load(); }));
      std::this_thread::sleep_for(50ms);  // it is blocked in its read

      const auto start = std::chrono::steady_clock::now();
      if (!destroy) EXPECT_TRUE(provider->Shutdown().ok());
      if (destroy) provider.reset();
      EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
      EXPECT_TRUE(Eventually([&] { return dropped.load(); }));
      provider.reset();
      EXPECT_TRUE(in_use.expired());
    }
  }
}

TEST(Provider, ClosingAQuietStreamFromAListener) {
  for (const bool destroy : {false, true}) {
    SCOPED_TRACE(destroy ? "destroyed" : "shut down");
    std::atomic<bool> ready{false};
    std::atomic<bool> dropped{false};
    TestServer server([&](const Request&, int, TestServer::Reply& r) {
      r.Stream();
      r.Event("features",
              json::array({Feature("1", "kwong", 1, "STRING", "tofu")}).dump());
      (void)Eventually([&] { return ready.load(); });
      r.Event("feature", Feature("1", "kwong", 2, "STRING", "uni").dump());
      dropped = r.WaitForDrop();
    });
    ProviderOptions options = OptionsFor(server);
    auto token = std::make_shared<int>(0);
    const std::weak_ptr<int> in_use = token;
    options.log = [token](LogLevel, std::string_view) {};
    token.reset();
    auto provider = Make(std::move(options));
    options = ProviderOptions();
    std::atomic<int64_t> took_ms{-1};
    std::atomic<bool> own_thread{false};
    provider->AddEventListener([&, test = std::this_thread::get_id()](
                                   const ProviderEvent& event) {
      if (event.type != ProviderEventType::kConfigurationChanged) return;
      own_thread = std::this_thread::get_id() != test;
      const auto start = std::chrono::steady_clock::now();
      if (destroy) {
        provider.reset();  // the last reference
      } else {
        EXPECT_TRUE(provider->Shutdown().ok());
      }
      took_ms = std::chrono::duration_cast<milliseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count();
    });
    ASSERT_TRUE(provider->Init(User("orm")).ok());
    ready = true;
    ASSERT_TRUE(Eventually([&] { return took_ms >= 0; }));
    EXPECT_LT(took_ms, 1000);
    EXPECT_TRUE(own_thread);
    EXPECT_TRUE(Eventually([&] { return dropped.load(); }));
    if (!destroy) provider.reset();
    EXPECT_TRUE(Eventually([&] { return in_use.expired(); }));
    EXPECT_EQ(server.request_count(), 1);
  }
}

TEST(Provider, ReportsChangesWithoutANewVersion) {
  const auto pastry = [](json changes = json::object()) {
    json feature = Feature("1", "kwong", 3, "STRING", "tofu");
    feature.update(changes);
    return feature;
  };
  for (const json& change :
       {json{{"value", "char-siu"}}, json{{"l", true}}, json{{"v", "fiona"}},
        json{{"type", "JSON"}}, json{{"id", "x"}}}) {
    for (const bool full_set : {true, false}) {
      SCOPED_TRACE(change.dump() + (full_set ? " in a set" : " alone"));
      FakeSource source;
      source.on_start = [&](FakeSource& s) {
        s.repository->NotifyFeatures(
            json::array({pastry(), Feature("2", "orm", 1, "STRING", "uni")}));
      };
      const auto provider = Make(FakeOptions(source));
      EventLog log(*provider);
      ASSERT_TRUE(provider->Init(User("ling")).ok());
      for (int i = 0; i < 2; ++i) {
        if (full_set) {
          source.repository->NotifyFeatures(json::array(
              {pastry(change), Feature("2", "orm", 1, "STRING", "uni")}));
        } else {
          source.repository->NotifyFeature(pastry(change));
        }
      }
      EXPECT_THAT(log.AtLeast(2), ElementsAre("READY", "CHANGED kwong"));
    }
  }
}

TEST(Provider, DoesNotReportAnotherContextsValues) {
  FakeSource source;
  source.on_start = source.on_context = [](FakeSource& s) {
    const SourceContext context = s.repository->CurrentContext();
    json feature = Feature("1", "who", 1, "STRING", context.header);
    feature["v"] = context.header;
    s.repository->NotifyFeatures(json::array({feature}),
                                 FeatureSource::kFeatureHub, context.generation);
  };
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  const auto provider = Make(options);
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  EXPECT_EQ(Read(*provider, "who", Eating("mango")), SnackHeader("mango"));
  EXPECT_THAT(log.AtLeast(1), ElementsAre("READY"));
}

TEST(Provider, ATransportThatThrows) {
  struct Throwing : Transport {
    explicit Throwing(std::shared_ptr<FeatureRepository> r)
        : repository(std::move(r)) {}
    void Start() override {
      repository->NotifyFeatures(
          json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
    }
    void RefreshIfStale(std::chrono::milliseconds) override {
      throw std::runtime_error("juad");
    }
    void ContextChanged() override { throw 7; }
    void Close() override {}
    std::shared_ptr<FeatureRepository> repository;
  };
  for (const bool send_context : {false, true}) {
    std::atomic<int> logged{0};
    ProviderOptions options;
    options.send_context = send_context;
    options.wait_for_ready = 100ms;
    options.log = [&logged](LogLevel level, std::string_view) {
      if (level >= LogLevel::kWarning) ++logged;
    };
    options.transport_factory = [](const TransportTarget& target) {
      return std::make_unique<Throwing>(target.repository);
    };
    const auto provider = Make(options);
    ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
    const auto details =
        *provider->GetStringEvaluation("kwong", "always wonder", Eating("char-siu"));
    EXPECT_EQ(details->GetValue(), "pastry");
    EXPECT_FALSE(details->GetErrorCode());
    EXPECT_EQ(logged, 1);
    if (send_context) {
      EXPECT_FALSE(provider->SetContext(Eating("mango")).ok());
      EXPECT_EQ(logged, 2);
    }
  }
}

// Conformance replaced-connection: closed and started again for the same user,
// a provider ignores whatever the first connection still brings.
TEST(Provider, AReplacedConnectionIsIgnored) {
  const auto features = [](int version, const char* value) {
    return json::array({Feature("1", "kwong", version, "STRING", value)});
  };
  for (const bool before_the_new_answer : {true, false}) {
    for (const std::string late : {"features", "rejected", "stale"}) {
      SCOPED_TRACE(late);
      FakeSource source;
      ProviderOptions options = FakeOptions(source);
      options.send_context = true;
      options.wait_for_ready = 5s;
      const auto provider = Make(options);
      // The first has not answered when it is closed.
      std::shared_ptr<FeatureRepository> old;
      std::atomic<bool> started{false};
      source.on_start = [&](FakeSource& s) {
        old = s.repository;
        started = true;
      };
      std::thread first([&] { (void)provider->Init(Eating("char-siu")); });
      EXPECT_TRUE(Eventually([&] { return started.load(); }));
      EXPECT_TRUE(provider->Shutdown().ok());
      first.join();
      EXPECT_TRUE(source.closed);
      ASSERT_NE(old, nullptr);
      const auto answer_late = [&] {
        const uint64_t generation = old->CurrentContext().generation;
        if (late == "features") {
          old->NotifyFeatures(features(9, "old"), FeatureSource::kFeatureHub,
                              generation);
        } else if (late == "rejected") {
          old->NotifyFailure("rejected", generation);
        } else {
          old->MarkEnvironmentStale(generation);
        }
      };
      source.on_start = [&](FakeSource& s) {
        EXPECT_NE(s.repository, old);
        if (before_the_new_answer) answer_late();
        s.repository->NotifyFeatures(features(1, "new"));
        if (!before_the_new_answer) answer_late();
      };
      EventLog log(*provider);
      ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
      EXPECT_EQ(Read(*provider, "kwong", Eating("char-siu")), "new");
      EXPECT_FALSE(provider->connection_failed());
      EXPECT_FALSE(provider->environment_stale());
      EXPECT_EQ(log.events(), std::vector<std::string>{"READY"});
      EXPECT_TRUE(provider->Shutdown().ok());
    }
  }
}

// So is what waited for a listener to return while it was replaced.
TEST(Provider, AReplacedConnectionsWaitingEventsAreDropped) {
  const auto features = [](int version) {
    return json::array({Feature("1", "kwong", version, "NUMBER", version)});
  };
  for (const std::string late : {"stale", "rejected"}) {
    SCOPED_TRACE(late);
    FakeSource source;
    int version = 1;
    source.on_start = [&](FakeSource& s) {
      s.repository->NotifyFeatures(features(version));
    };
    const auto provider = Make(FakeOptions(source));
    EventLog log(*provider);
    // The change is not lost: READY is given again, once it can be read.
    std::vector<double> when_ready;
    provider->AddEventListener([&](const ProviderEvent& event) {
      if (event.type != ProviderEventType::kReady) return;
      when_ready.push_back(
          (*provider->GetDoubleEvaluation("kwong", 0, User("ling")))
              ->GetValue());
    });
    std::vector<ConnectionEvent> connection_events;
    provider->AddConnectionEventListener(
        [&](ConnectionEvent event) { connection_events.push_back(event); });
    bool replaced = false;
    provider->AddEventListener([&](const ProviderEvent&) {
      if (std::exchange(replaced, true)) return;
      version = 2;
      source.repository->NotifyFeatures(features(version));
      if (late == "stale") {
        source.repository->MarkEnvironmentStale();
      } else {
        source.repository->NotifyFailure("rejected");
      }
      EXPECT_TRUE(provider->Shutdown().ok());
      EXPECT_TRUE(provider->Init(User("ling")).ok());
    });
    EXPECT_TRUE(provider->Init(User("ling")).ok());
    EXPECT_EQ(log.events(), (std::vector<std::string>{"READY", "READY"}));
    EXPECT_THAT(when_ready, ElementsAre(1, 2));
    EXPECT_TRUE(connection_events.empty());
    EXPECT_FALSE(provider->environment_stale());
    EXPECT_FALSE(provider->connection_failed());
    // The new one's own events are still given.
    source.repository->MarkEnvironmentStale();
    EXPECT_THAT(log.events(), ElementsAre("READY", "READY", "STALE"));
    EXPECT_THAT(connection_events,
                ElementsAre(ConnectionEvent::kEnvironmentStale));
  }
}

// Conformance listeners-still-true.
TEST(Provider, AListenerIsToldOnlyWhatIsStillTrue) {
  enum class Then { kReplaced, kReplacedAndFailed, kClosed };
  for (const bool stale : {false, true}) {
    for (const Then then :
         {Then::kReplaced, Then::kReplacedAndFailed, Then::kClosed}) {
      SCOPED_TRACE(stale);
      SCOPED_TRACE(static_cast<int>(then));
      const auto stop = [stale](FeatureRepository& repository) {
        stale ? repository.MarkEnvironmentStale()
              : repository.NotifyFailure("rejected");
      };
      FakeSource source;
      bool stop_at_once = false;
      source.on_start = [&](FakeSource& s) {
        s.repository->NotifyFeatures(
            json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
        if (stop_at_once) stop(*s.repository);
      };
      const auto provider = Make(FakeOptions(source));
      int first = 0;
      int second = 0;
      provider->AddConnectionEventListener([&](ConnectionEvent) {
        if (++first > 1) return;
        EXPECT_TRUE(provider->Shutdown().ok());
        if (then == Then::kClosed) return;
        stop_at_once = then == Then::kReplacedAndFailed;
        EXPECT_TRUE(provider->Init(User("ling")).ok());
      });
      provider->AddConnectionEventListener([&](ConnectionEvent) { ++second; });
      EventLog log(*provider);
      ASSERT_TRUE(provider->Init(User("ling")).ok());
      // Kept, as a transport would.
      const std::shared_ptr<FeatureRepository> old = source.repository;
      stop(*old);
      EXPECT_EQ(first, then == Then::kReplacedAndFailed ? 2 : 1);
      EXPECT_EQ(second, then == Then::kReplaced ? 0 : 1);
      const std::vector<std::string> events = log.events();
      EXPECT_EQ(std::count(events.begin(), events.end(), "STALE"),
                then == Then::kReplaced ? 0 : 1);
    }
  }
}

// Conformance replaced-connection-starts-afresh: the provider is shut down and
// initialised again.
TEST(Provider, StartsAfreshAfterItsConnectionStopped) {
  const auto with_plan = [](const char* plan) {
    return openfeature::EvaluationContext::Builder()
        .WithTargetingKey("ling")
        .WithAttribute("plan", plan)
        .Build();
  };
  for (const ConnectMode mode :
       {ConnectMode::kActivePolling, ConnectMode::kPassivePolling,
        ConnectMode::kStreaming}) {
    for (const bool stale : {false, true}) {
      SCOPED_TRACE(static_cast<int>(mode));
      SCOPED_TRACE(stale);
      const bool streaming = mode == ConnectMode::kStreaming;
      std::atomic<bool> stop{false};
      std::atomic<int> streams{0};
      TestServer server([&](const Request& request, int, TestServer::Reply& r) {
        const json features = json::array(
            {Feature("1", "who", 1, "STRING", request.Header("x-featurehub"))});
        if (!streaming) {
          if (!stop) return r.Send(200, Body(features));
          return stale ? r.Send(236, Body(features)) : r.Send(403);
        }
        if (stop && !stale) return r.Send(403);
        r.Stream();
        r.Event("features", features.dump());
        const int stream = ++streams;
        for (int i = 0; i < 2000 && !stop && stream == streams; ++i) {
          std::this_thread::sleep_for(5ms);
        }
        if (stop && stale) r.Event("config", R"({"edge.stale":true})");
        if (stop && stale) r.Hang();
      });
      ProviderOptions options =
          streaming ? OptionsFor(server, kServerKey)
                    : PollingOptions(server, 30ms, kServerKey, mode);
      const auto provider = Make(options);
      EventLog log(*provider);
      std::atomic<int> told{0};
      provider->AddConnectionEventListener([&](ConnectionEvent event) {
        EXPECT_EQ(event, stale ? ConnectionEvent::kEnvironmentStale
                               : ConnectionEvent::kConnectionFailed);
        ++told;
      });
      std::vector<std::string> events;
      for (int round = 1; round <= 3; ++round) {
        stop = false;
        // Changed while it was stopped: the first request has the new one.
        const std::string plan = "plan" + std::to_string(round);
        const std::string wire = "plan=" + plan + ",userkey=ling";
        const size_t before = server.requests().size();
        ASSERT_TRUE(provider->Init(with_plan(plan.c_str())).ok());
        EXPECT_EQ(server.requests().at(before).Header("x-featurehub"), wire);
        EXPECT_FALSE(provider->connection_failed());
        EXPECT_FALSE(provider->environment_stale());
        EXPECT_TRUE(provider->IsReady());
        EXPECT_EQ(Read(*provider, "who", with_plan(plan.c_str())), wire);
        // It fetches again: for a change of the user's plan, and updates.
        EXPECT_EQ(Read(*provider, "who", with_plan("paid")),
                  "plan=paid,userkey=ling");
        if (!streaming) {
          const size_t polls = server.requests().size();
          EXPECT_TRUE(Eventually([&] {
            Read(*provider, "who", with_plan("paid"));
            return server.requests().size() > polls;
          }));
        }
        EXPECT_EQ(told, round - 1);

        stop = true;
        EXPECT_TRUE(Eventually([&] {
          Read(*provider, "who", with_plan("paid"));
          return told == round;
        }));
        EXPECT_EQ(provider->connection_failed(), !stale);
        EXPECT_EQ(provider->environment_stale(), stale);
        EXPECT_EQ(Read(*provider, "who", with_plan("paid")),
                  "plan=paid,userkey=ling");
        events.insert(events.end(), {"READY", "STALE"});
        EXPECT_EQ(log.AtLeast(events.size()), events);
        ASSERT_TRUE(provider->Shutdown().ok());
      }
      if (stale) continue;
      // Rejected before any features, and then not.
      EXPECT_FALSE(provider->Init(with_plan("free")).ok());
      EXPECT_EQ((*provider->GetStringEvaluation("who", "d", with_plan("free")))
                    ->GetErrorCode(),
                ErrorCode::kProviderFatal);
      ASSERT_TRUE(provider->Shutdown().ok());
      stop = false;
      ASSERT_TRUE(provider->Init(with_plan("free")).ok());
      EXPECT_EQ(Read(*provider, "who", with_plan("free")),
                "plan=free,userkey=ling");
      EXPECT_FALSE(provider->connection_failed());
      ++streams;  // ends the last one
    }
  }
}

// A provider that was rejected is not fatal once it is registered again: when
// polling passively, a read has to be able to make the next request.
TEST(Provider, IsNotFatalOnceRegisteredAgain) {
  std::atomic<int> status{403};
  TestServer server([&](const Request& request, int, TestServer::Reply& r) {
    if (status != 200) return r.Send(status);
    r.Send(200, Body(json::array({Feature("1", "who", 1, "STRING",
                                          request.Header("x-featurehub"))})));
  });
  ProviderOptions options =
      PollingOptions(server, 30ms, kServerKey, ConnectMode::kPassivePolling);
  options.wait_for_ready = 500ms;
  const auto provider = Make(options);
  EventLog log(*provider);
  const auto ling = EvaluationContext::Builder()
                        .WithTargetingKey("ling")
                        .WithAttribute("plan", "paid")
                        .Build();
  OpenFeatureAPI& api = OpenFeatureAPI::GetInstance();
  api.SetEvaluationContext(ling);
  api.SetProviderAndWait(provider);
  EXPECT_EQ(api.GetClient()->GetStringDetails("who", "d").GetErrorCode(),
            ErrorCode::kProviderFatal);
  api.Shutdown();

  status = 503;
  api.SetProviderAndWait(provider);
  EXPECT_FALSE(provider->connection_failed());
  EXPECT_EQ(api.GetClient()->GetStringDetails("who", "d").GetErrorCode(),
            ErrorCode::kProviderNotReady);
  EXPECT_EQ(log.AtLeast(2), (std::vector<std::string>{"ERROR PROVIDER_FATAL",
                                                      "ERROR GENERAL"}));
  status = 200;
  EXPECT_TRUE(Eventually([&] {
    return api.GetClient()->GetStringValue("who", "d") ==
           "plan=paid,userkey=ling";
  }));
  EXPECT_EQ(log.AtLeast(3).back(), "READY");
  api.Shutdown();
  api.SetEvaluationContext(EvaluationContext::Builder().Build());
}

// An application's factory can report a failure before it returns.
TEST(Provider, AFailureWhileTheConnectionIsMade) {
  FakeSource source;
  ProviderOptions options = FakeOptions(source);
  bool reject = false;
  options.transport_factory = [&, make = source.Factory()](
                                  const TransportTarget& target) {
    auto transport = make(target);
    if (reject) target.repository->NotifyFailure("rejected");
    return transport;
  };
  const auto provider = Make(options);
  EventLog log(*provider);
  source.on_start = [](FakeSource& s) {
    s.repository->NotifyFeatures(
        json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
  };
  ASSERT_TRUE(provider->Init(EvaluationContext::Builder().Build()).ok());
  ASSERT_TRUE(provider->Shutdown().ok());
  reject = true;
  source.on_start = nullptr;
  EXPECT_FALSE(provider->Init(EvaluationContext::Builder().Build()).ok());
  EXPECT_TRUE(provider->connection_failed());
  EXPECT_EQ(log.AtLeast(2),
            (std::vector<std::string>{"READY", "ERROR PROVIDER_FATAL"}));
  ASSERT_TRUE(provider->Shutdown().ok());
}

// Reading a flag with the user's new plan asks for it, and waits, though no
// features have come yet.
TEST(Provider, ANewPlanBeforeAnyFeatures) {
  const auto with_plan = [](const char* plan) {
    return EvaluationContext::Builder()
        .WithTargetingKey("ling")
        .WithAttribute("plan", plan)
        .Build();
  };
  for (const ConnectMode mode :
       {ConnectMode::kActivePolling, ConnectMode::kPassivePolling,
        ConnectMode::kStreaming}) {
    SCOPED_TRACE(static_cast<int>(mode));
    std::atomic<int> paid_requests{0};
    TestServer server([&](const Request& request, int, TestServer::Reply& r) {
      const std::string context = request.Header("x-featurehub");
      if (context != "plan=paid,userkey=ling") return r.Send(503);
      if (++paid_requests == 1) std::this_thread::sleep_for(250ms);
      const json features =
          json::array({Feature("1", "who", 1, "STRING", context)});
      if (mode != ConnectMode::kStreaming) return r.Send(200, Body(features));
      r.Stream();
      r.Event("features", features.dump());
      r.Hang();
    });
    ProviderOptions options =
        mode == ConnectMode::kStreaming
            ? OptionsFor(server, kServerKey)
            : PollingOptions(server, 60s, kServerKey, mode);
    options.reconnect_policy.status_delay = 60s;
    options.wait_for_ready = 100ms;
    const auto provider = Make(options);
    ASSERT_FALSE(provider->Init(with_plan("free")).ok());
    // For its own plan it does not wait.
    auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(Read(*provider, "who", with_plan("free")), "always wonder");
    EXPECT_LT(std::chrono::steady_clock::now() - start, 80ms);
    // Not in time, and then the next read waits for the same request.
    start = std::chrono::steady_clock::now();
    EXPECT_EQ(Read(*provider, "who", with_plan("paid")), "always wonder");
    EXPECT_GE(std::chrono::steady_clock::now() - start, 100ms);
    EXPECT_TRUE(Eventually([&] {
      return Read(*provider, "who", with_plan("paid")) ==
             "plan=paid,userkey=ling";
    }));
    EXPECT_EQ(paid_requests, 1);
    ASSERT_TRUE(provider->Shutdown().ok());
  }
}

// What an application's own factory can do wrong: it is asked once.
TEST(Provider, AFactoryThatFails) {
  enum class Fault { kNothing, kThrows, kThrowsAnything, kThrowsWithFeatures };
  for (const Fault fault : {Fault::kNothing, Fault::kThrows,
                            Fault::kThrowsAnything, Fault::kThrowsWithFeatures}) {
    SCOPED_TRACE(static_cast<int>(fault));
    int asked = 0;
    ProviderOptions options;
    options.send_context = true;
    options.wait_for_ready = 5s;
    options.log = [](LogLevel, std::string_view) {};
    options.transport_factory =
        [&](const TransportTarget& target) -> std::unique_ptr<Transport> {
      ++asked;
      if (fault == Fault::kThrows) throw std::runtime_error("juad");
      if (fault == Fault::kThrowsAnything) throw 7;
      if (fault == Fault::kThrowsWithFeatures) {
        target.repository->NotifyFeatures(
            json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
        throw 7;
      }
      return nullptr;
    };
    const auto provider = Make(options);
    const auto start = std::chrono::steady_clock::now();
    absl::Status status;
    ASSERT_NO_THROW(status = provider->Init(Eating("tofu")));
    EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
    const bool has_features = fault == Fault::kThrowsWithFeatures;
    EXPECT_EQ(status.ok(), has_features) << status;
    EXPECT_TRUE(provider->connection_failed());
    EXPECT_EQ(provider->IsReady(), has_features);  // Stale
    EXPECT_EQ(Read(*provider, "kwong", Eating("tofu")),
              has_features ? "pastry" : "always wonder");
    EXPECT_FALSE(provider->SetContext(Eating("char-siu")).ok());
    EXPECT_EQ(asked, 1);
    ASSERT_TRUE(provider->Shutdown().ok());
  }
}

// Conformance transport-context-again.
TEST(Provider, AConnectionThatFailedToTakeTheContextIsToldAgain) {
  FakeSource source;
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  options.wait_for_ready = 50ms;
  const auto send = [](FakeSource& s) {
    const SourceContext context = s.repository->CurrentContext();
    s.repository->NotifyFeatures(
        json::array({Feature("1", "who", 1, "STRING", context.header)}),
        FeatureSource::kFeatureHub, context.generation);
  };
  source.on_start = send;
  const auto provider = Make(options);
  for (const bool replacement : {false, true}) {
    SCOPED_TRACE(replacement);
    ASSERT_TRUE(provider->Init(Eating("tofu")).ok());
    source.context_changes = 0;
    source.on_context = [](FakeSource&) { throw std::runtime_error("juad"); };
    EXPECT_FALSE(provider->SetContext(Eating("char-siu")).ok());
    source.on_context = send;
    EXPECT_EQ(Read(*provider, "who", Eating("char-siu")), "always wonder");
    EXPECT_EQ(source.context_changes, 1);
    EXPECT_TRUE(provider->SetContext(Eating("char-siu")).ok());
    EXPECT_EQ(source.context_changes, 2);
    EXPECT_EQ(Read(*provider, "who", Eating("pastry")), SnackHeader("pastry"));
    EXPECT_EQ(source.context_changes, 3);
    ASSERT_TRUE(provider->Shutdown().ok());
  }
}

// Conformance listeners-still-true, with threads: a listener waits for another
// thread that uses the provider. No lock or thread is waited for in return.
TEST(Provider, AListenerThatWaitsForAnotherThread) {
  const auto with_plan = [](const char* plan) {
    return EvaluationContext::Builder()
        .WithTargetingKey("ling")
        .WithAttribute("plan", plan)
        .Build();
  };
  enum class Source { kPolling, kPassive, kStreaming, kCustom, kCustomAsMade };
  for (const bool replace : {true, false}) {
    for (const Source from :
         {Source::kPolling, Source::kPassive, Source::kStreaming,
          Source::kCustom, Source::kCustomAsMade}) {
      if (!replace && from == Source::kCustomAsMade) continue;  // none to use
      SCOPED_TRACE(replace);
      SCOPED_TRACE(static_cast<int>(from));
      std::atomic<int> version{1};
      std::atomic<bool> reject{false};
      TestServer server([&](const Request& request, int, TestServer::Reply& r) {
        if (reject) return r.Send(403);
        const json features =
            json::array({Feature("1", "who", version, "STRING",
                                 request.Header("x-featurehub"))});
        if (from != Source::kStreaming) return r.Send(200, Body(features));
        r.Stream();
        r.Event("features", features.dump());
        for (int i = 0; i < 400 && version == 1 && !reject; ++i) {
          std::this_thread::sleep_for(5ms);
        }
        if (reject) return;
        json changed = features;
        changed[0]["version"] = 2;
        r.Event("features", changed.dump());
        r.Hang();
      });
      ProviderOptions options =
          from == Source::kStreaming
              ? OptionsFor(server, kServerKey)
              : PollingOptions(server, 20ms, kServerKey,
                               from == Source::kPassive
                                   ? ConnectMode::kPassivePolling
                                   : ConnectMode::kActivePolling);
      options.reconnect_policy.network_delay = 5ms;
      options.wait_for_ready = 6s;
      std::shared_ptr<FeatureRepository> repository;
      if (from == Source::kCustom || from == Source::kCustomAsMade) {
        struct Custom : Transport {
          explicit Custom(std::shared_ptr<FeatureRepository> r)
              : repository(std::move(r)) {}
          void Start() override { ContextChanged(); }
          void ContextChanged() override {
            const SourceContext context = repository->CurrentContext();
            repository->NotifyFeatures(
                json::array({Feature("1", "who", ++sent, "STRING",
                                     context.header)}),
                FeatureSource::kFeatureHub, context.generation);
          }
          void Close() override {}
          std::shared_ptr<FeatureRepository> repository;
          int sent = 0;
        };
        options.transport_factory = [&](const TransportTarget& target) {
          repository = target.repository;
          if (from == Source::kCustomAsMade && reject.exchange(false)) {
            target.repository->NotifyFailure("rejected");
          }
          return std::make_unique<Custom>(target.repository);
        };
      }
      const auto provider = Make(options);
      std::atomic<int> told{0};
      std::atomic<bool> done{false};
      const auto use_it = [&] {
        if (told++ > 0) return;
        const auto start = std::chrono::steady_clock::now();
        // Not joined: a hang is a failure, not the end of the tests.
        auto finished = std::make_shared<std::atomic<bool>>(false);
        std::thread([&, finished] {
          if (replace) {
            reject = false;
            EXPECT_TRUE(provider->Shutdown().ok());
            EXPECT_TRUE(provider->Init(with_plan("free")).ok());
            EXPECT_TRUE(provider->SetContext(with_plan("paid")).ok());
            EXPECT_EQ(Read(*provider, "who", with_plan("paid")),
                      "plan=paid,userkey=ling");
          } else {
            // The plan it has: another's features need the thread that waits.
            EXPECT_EQ(Read(*provider, "who", with_plan("free")),
                      "plan=free,userkey=ling");
          }
          *finished = true;
        }).detach();
        EXPECT_TRUE(Eventually([&] { return finished->load(); }));
        EXPECT_LT(std::chrono::steady_clock::now() - start, 4s);
        done = true;
      };
      if (replace) {
        provider->AddConnectionEventListener([&](ConnectionEvent) { use_it(); });
      } else {
        provider->AddEventListener([&](const ProviderEvent& event) {
          if (event.type == ProviderEventType::kConfigurationChanged) use_it();
        });
      }
      if (from == Source::kCustomAsMade) {
        reject = true;
        EXPECT_FALSE(provider->Init(with_plan("free")).ok());
      } else {
        ASSERT_TRUE(provider->Init(with_plan("free")).ok());
        // Kept, as a transport would.
        const std::shared_ptr<FeatureRepository> old = repository;
        if (from == Source::kCustom && replace) {
          old->NotifyFailure("rejected");
        } else if (from == Source::kCustom) {
          old->NotifyFeature(
              Feature("1", "who", 9, "STRING", "plan=free,userkey=ling"));
        } else if (replace) {
          reject = true;
        } else {
          version = 2;
        }
      }
      EXPECT_TRUE(Eventually([&] {
        if (from == Source::kPassive && told == 0) {
          Read(*provider, "who", with_plan("free"));
        }
        return done.load();
      }));
      EXPECT_FALSE(provider->connection_failed());
      ASSERT_TRUE(provider->Shutdown().ok());
    }
  }
}

// The same for what a connection reports as it is told the context, and as a
// flag is read.
TEST(Provider, AListenerThatWaitsForAnotherThreadsRead) {
  struct Custom : Transport {
    explicit Custom(std::shared_ptr<FeatureRepository> r)
        : repository(std::move(r)) {}
    void Start() override { Send(); }
    void ContextChanged() override { Send(); }
    void RefreshIfStale(std::chrono::milliseconds) override {
      if (refresh.exchange(false)) Send();
    }
    void Close() override {}
    void Send() {
      const SourceContext context = repository->CurrentContext();
      repository->NotifyFeatures(
          json::array({Feature("1", "who", ++sent, "STRING", context.header)}),
          FeatureSource::kFeatureHub, context.generation);
    }
    std::shared_ptr<FeatureRepository> repository;
    std::atomic<int> sent{0};
    std::atomic<bool> refresh{false};
  };
  Custom* custom = nullptr;
  ProviderOptions options;
  options.send_context = true;
  options.wait_for_ready = 3s;
  options.log = [](LogLevel, std::string_view) {};
  options.transport_factory = [&](const TransportTarget& target) {
    auto made = std::make_unique<Custom>(target.repository);
    custom = made.get();
    return made;
  };
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("tofu")).ok());
  std::string snack;
  int told = 0;
  const auto read = [&] {
    ++told;
    std::thread([&] {
      EXPECT_EQ(Read(*provider, "who", Eating(snack)), SnackHeader(snack));
    }).join();
  };
  provider->AddEventListener([&](const ProviderEvent&) { read(); });
  // Told that readiness is Stale, before the new features are asked for.
  custom->repository->AddReadinessListener([&](Readiness) { read(); });
  const auto start = std::chrono::steady_clock::now();
  snack = "char-siu";
  EXPECT_EQ(Read(*provider, "who", Eating(snack)), SnackHeader(snack));
  snack = "pastry";
  EXPECT_TRUE(provider->SetContext(Eating(snack)).ok());
  custom->refresh = true;
  EXPECT_EQ(Read(*provider, "who", Eating(snack)), SnackHeader(snack));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
  EXPECT_GE(told, 3);
  ASSERT_TRUE(provider->Shutdown().ok());
}

// Conformance listeners-still-true: what a listener does that needs the
// connection does not wait for the listener itself, however long it takes.
TEST(Provider, AListenerThatNeedsTheConnection) {
  for (const ConnectMode mode :
       {ConnectMode::kPassivePolling, ConnectMode::kActivePolling,
        ConnectMode::kStreaming}) {
    for (const bool on_another_thread : {false, true}) {
      SCOPED_TRACE(static_cast<int>(mode));
      SCOPED_TRACE(on_another_thread);
      const bool streaming = mode == ConnectMode::kStreaming;
      std::atomic<int> version{1};
      TestServer server([&](const Request& request, int, TestServer::Reply& r) {
        const std::string context = request.Header("x-featurehub");
        const auto features = [&] {
          return json::array(
              {Feature("1", "who", version, "STRING", context)});
        };
        if (!streaming) return r.Send(200, Body(features()));
        r.Stream();
        r.Event("features", features().dump());
        for (int i = 0; i < 400 && version == 1; ++i) {
          std::this_thread::sleep_for(5ms);
        }
        r.Event("features", features().dump());
        r.Hang();
      });
      ProviderOptions options = streaming
                                    ? OptionsFor(server, kServerKey)
                                    : PollingOptions(server, 20ms, kServerKey, mode);
      options.wait_for_ready = 4s;
      const auto provider = Make(options);
      std::atomic<int> told{0};
      std::atomic<bool> done{false};
      const auto use_it = [&] {
        std::this_thread::sleep_for(50ms);  // the interval has passed
        EXPECT_EQ(Read(*provider, "who", Eating("tofu")), SnackHeader("tofu"));
        EXPECT_TRUE(provider->SetContext(Eating("pastry")).ok());
        EXPECT_EQ(Read(*provider, "who", Eating("pastry")),
                  SnackHeader("pastry"));
      };
      provider->AddEventListener([&](const ProviderEvent& event) {
        if (event.type != ProviderEventType::kConfigurationChanged) return;
        if (told++ > 0) return;
        const auto start = std::chrono::steady_clock::now();
        on_another_thread ? std::thread(use_it).join() : use_it();
        EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
        done = true;
      });
      ASSERT_TRUE(provider->Init(Eating("tofu")).ok());
      version = 2;
      EXPECT_TRUE(Eventually([&] {
        if (told == 0) Read(*provider, "who", Eating("tofu"));
        return done.load();
      }));
      ASSERT_TRUE(provider->Shutdown().ok());
    }
  }
}

// Shutting down waits for a listener, but not for one that waits for it.
TEST(Provider, ShuttingDownWaitsForAListener) {
  for (const auto takes : {200ms, 3000ms}) {
    TestServer server([](const Request&, int n, TestServer::Reply& r) {
      r.Send(200, Body(json::array({Feature("1", "kwong", n, "NUMBER", n)})));
    });
    const auto provider = Make(PollingOptions(server, 20ms));
    const auto told = std::make_shared<std::atomic<int>>(0);
    const auto finished = std::make_shared<std::atomic<int>>(0);
    provider->AddEventListener([told, finished, takes](const ProviderEvent& e) {
      if (e.type != ProviderEventType::kConfigurationChanged) return;
      ++*told;
      std::this_thread::sleep_for(takes);
      ++*finished;
    });
    ASSERT_TRUE(provider->Init(User("ling")).ok());
    ASSERT_TRUE(Eventually([&] { return *told > 0; }));
    const auto start = std::chrono::steady_clock::now();
    ASSERT_TRUE(provider->Shutdown().ok());
    if (takes < 1s) {
      EXPECT_EQ(*finished, *told);
    } else {
      EXPECT_LT(std::chrono::steady_clock::now() - start, 2500ms);
    }
    const int count = *told;
    std::this_thread::sleep_for(100ms);
    if (takes < 1s) EXPECT_EQ(*told, count);
  }
}

// So does a thread that has itself called listeners before.
TEST(Provider, ShuttingDownWaitsForAListenerWhoseThreadIsStarting) {
  for (int i = 0; i < 200; ++i) {
    const auto dispatcher = std::make_shared<internal::Dispatcher>();
    dispatcher->Post([] {});
    dispatcher->Drain();
    std::atomic<bool> told{false};
    internal::WorkerThread worker;
    worker.Start([&] {
      dispatcher->Post([&] { told = true; });
      dispatcher->DrainApplications(dispatcher, nullptr);
    });
    worker.Stop();
    dispatcher->WaitForOwnThread(std::chrono::steady_clock::now() + 5s);
    const bool was_told = told;
    EXPECT_TRUE(Eventually([&] { return told.load(); }));
    ASSERT_TRUE(was_told) << i;
  }
}

// A connection that is told of a change as it starts, before it can be told of
// another: listeners are told once it can.
TEST(Provider, AListenerToldAsTheConnectionStarts) {
  struct Custom : Transport {
    explicit Custom(std::shared_ptr<FeatureRepository> r)
        : repository(std::move(r)) {}
    void Start() override {
      Send();
      Send();
    }
    void ContextChanged() override { Send(); }
    void Close() override {}
    void Send() {
      const SourceContext context = repository->CurrentContext();
      repository->NotifyFeatures(
          json::array({Feature("1", "who", ++sent, "STRING", context.header)}),
          FeatureSource::kFeatureHub, context.generation);
    }
    std::shared_ptr<FeatureRepository> repository;
    int sent = 0;
  };
  FeatureHubProvider* provider = nullptr;
  ProviderOptions options;
  options.send_context = true;
  options.wait_for_ready = 3s;
  options.log = [](LogLevel, std::string_view) {};
  int told = 0;
  std::shared_ptr<FeatureRepository> repository;
  options.transport_factory = [&](const TransportTarget& target) {
    repository = target.repository;
    target.repository->AddFeaturesChangedListener([&](const auto&) {
      if (told++ > 0) return;
      std::thread([&] {
        EXPECT_EQ(Read(*provider, "who", Eating("pastry")),
                  SnackHeader("pastry"));
        EXPECT_TRUE(provider->SetContext(Eating("pastry")).ok());
      }).join();
    });
    return std::make_unique<Custom>(target.repository);
  };
  const auto owner = Make(options);
  provider = owner.get();
  const auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(owner->Init(Eating("tofu")).ok());
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
  EXPECT_GE(told, 1);
  EXPECT_EQ(repository->CurrentContext().header, SnackHeader("pastry"));
  EXPECT_EQ(Read(*owner, "who", Eating("pastry")), SnackHeader("pastry"));
  ASSERT_TRUE(owner->Shutdown().ok());
}

// Conformance listeners-still-true: one that finishes being made after another
// thread has replaced it is closed, and changes nothing.
TEST(Provider, AConnectionThatIsMadeTooLate) {
  struct Custom : Transport {
    Custom(int n, std::shared_ptr<FeatureRepository> r, std::atomic<int>* c)
        : number(n), repository(std::move(r)), closed(c) {}
    void Start() override {
      if (number == 1) {
        // What it reports is ignored: another has taken its place.
        repository->NotifyFeatures(
            json::array({Feature("1", "kwong", 9, "STRING", "too late")}));
        repository->MarkEnvironmentStale();
        repository->NotifyFailure("rejected");
        return;
      }
      repository->NotifyFeatures(
          json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
    }
    void Close() override { *closed = number; }
    const int number;
    std::shared_ptr<FeatureRepository> repository;
    std::atomic<int>* closed;
  };
  std::atomic<int> made{0};
  std::atomic<int> closed{0};
  std::atomic<bool> replaced{false};
  ProviderOptions options;
  options.wait_for_ready = 5s;
  options.log = [](LogLevel, std::string_view) {};
  options.transport_factory = [&](const TransportTarget& target) {
    const int number = ++made;
    if (number == 1) EXPECT_TRUE(Eventually([&] { return replaced.load(); }));
    return std::make_unique<Custom>(number, target.repository, &closed);
  };
  const auto provider = Make(options);
  EventLog log(*provider);
  std::thread late([&] { EXPECT_FALSE(provider->Init(User("ling")).ok()); });
  ASSERT_TRUE(Eventually([&] { return made == 1; }));
  ASSERT_TRUE(provider->Shutdown().ok());
  EXPECT_TRUE(provider->Init(User("ling")).ok());
  replaced = true;
  late.join();
  EXPECT_EQ(closed, 1);
  EXPECT_FALSE(provider->connection_failed());
  EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
  EXPECT_EQ(log.events(), std::vector<std::string>{"READY"});
  ASSERT_TRUE(provider->Shutdown().ok());
  EXPECT_EQ(closed, 2);
}

// Conformance transport-context-again, with a store: its features are used
// while an application's own connection is asked again, until that answers.
TEST(Provider, AConnectionIsAskedAgainWhileAStoreHasAnswered) {
  struct Stored : FeatureStore {
    absl::Status Attach(const FeatureStoreTarget& target) override {
      target.repository->NotifyFeatures(
          json::array({Feature("1", "who", 1, "STRING", "stored")}),
          FeatureSource::kStore);
      return absl::OkStatus();
    }
  };
  FakeSource source;
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  options.stores = {std::make_shared<Stored>()};
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("tofu")).ok());
  source.on_context = [](FakeSource&) { throw std::runtime_error("juad"); };
  EXPECT_TRUE(provider->SetContext(Eating("tofu")).ok());
  EXPECT_EQ(source.context_changes, 1);
  EXPECT_EQ(Read(*provider, "who", Eating("tofu")), "stored");
  EXPECT_EQ(source.repository->readiness(), Readiness::kReady);
  source.on_context = [](FakeSource& s) {
    s.repository->NotifyFeatures(
        json::array({Feature("1", "who", 2, "STRING", "FeatureHub's")}));
  };
  EXPECT_TRUE(provider->SetContext(Eating("tofu")).ok());
  EXPECT_EQ(source.context_changes, 2);
  EXPECT_EQ(Read(*provider, "who", Eating("tofu")), "FeatureHub's");
  // It has answered.
  EXPECT_TRUE(provider->SetContext(Eating("tofu")).ok());
  EXPECT_EQ(source.context_changes, 2);
  ASSERT_TRUE(provider->Shutdown().ok());
}

// The replacement a listener starts is refused: the event is still true, and
// the next listener is told, whichever thread it was started from.
TEST(Provider, AListenerWhoseReplacementIsRefused) {
  for (const bool on_another_thread : {false, true}) {
    SCOPED_TRACE(on_another_thread);
    FakeSource source;
    source.on_start = [](FakeSource& s) {
      s.repository->NotifyFeatures(
          json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
    };
    ProviderOptions options = FakeOptions(source);
    options.edge_url = "http://127.0.0.1:1";
    options.api_key = kServerKey;
    const auto provider = Make(options);
    const auto replace = [&] {
      EXPECT_TRUE(provider->Shutdown().ok());
      EXPECT_FALSE(provider->Init(User("sirilak")).ok());  // refused
    };
    int second = 0;
    provider->AddConnectionEventListener([&](ConnectionEvent) {
      on_another_thread ? std::thread(replace).join() : replace();
    });
    provider->AddConnectionEventListener([&](ConnectionEvent) { ++second; });
    ASSERT_TRUE(provider->Init(User("ling")).ok());
    source.repository->NotifyFailure("rejected");
    EXPECT_EQ(second, 1);
  }
}

// A listener told of the new connection's failure replaces it again: the newest
// one is used, for reads and for a change of the user's plan.
TEST(Provider, ReplacedAgainFromAListener) {
  const auto with_plan = [](const char* plan) {
    return EvaluationContext::Builder()
        .WithTargetingKey("ling")
        .WithAttribute("plan", plan)
        .Build();
  };
  for (const bool while_made : {true, false}) {
    SCOPED_TRACE(while_made);
    struct Connection : Transport {
      Connection(int n, std::shared_ptr<FeatureRepository> r,
                 std::vector<std::string>* c)
          : number(n), repository(std::move(r)), calls(c) {}
      void Start() override {
        if (number != 2) Send();
      }
      void ContextChanged() override {
        calls->push_back(std::to_string(number) + " " +
                         repository->CurrentContext().header);
        Send();
      }
      void Close() override {
        calls->push_back(std::to_string(number) + " closed");
      }
      void Send() {
        const SourceContext context = repository->CurrentContext();
        repository->NotifyFeatures(
            json::array({Feature("1", "who", 1, "STRING",
                                 std::to_string(number) + context.header)}),
            FeatureSource::kFeatureHub, context.generation);
      }
      const int number;
      const std::shared_ptr<FeatureRepository> repository;
      std::vector<std::string>* const calls;
    };
    int made = 0;
    std::vector<std::string> calls;
    ProviderOptions options;
    options.send_context = true;
    options.wait_for_ready = 100ms;
    options.log = [](LogLevel, std::string_view) {};
    options.transport_factory = [&](const TransportTarget& target) {
      auto connection =
          std::make_unique<Connection>(++made, target.repository, &calls);
      // The second one's failure: as it is made, or none but a timeout.
      if (connection->number == 2 && while_made) {
        target.repository->NotifyFailure("rejected");
      }
      return connection;
    };
    const auto provider = Make(options);
    const auto replace = [&] {
      EXPECT_TRUE(provider->Shutdown().ok());
      EXPECT_TRUE(provider->Init(with_plan("free")).ok());
    };
    provider->AddConnectionEventListener([&](ConnectionEvent) {
      if (made == 2) replace();
    });
    provider->AddEventListener([&](const ProviderEvent& event) {
      if (event.type == ProviderEventType::kError && made == 2) replace();
    });
    ASSERT_TRUE(provider->Init(with_plan("free")).ok());
    ASSERT_TRUE(provider->Shutdown().ok());
    (void)provider->Init(with_plan("free"));
    EXPECT_EQ(made, 3);
    EXPECT_FALSE(provider->connection_failed());
    EXPECT_EQ(Read(*provider, "who", with_plan("free")),
              "3plan=free,userkey=ling");
    EXPECT_TRUE(provider->SetContext(with_plan("paid")).ok());
    EXPECT_EQ(Read(*provider, "who", with_plan("paid")),
              "3plan=paid,userkey=ling");
    EXPECT_EQ(calls, (std::vector<std::string>{"1 closed", "2 closed",
                                               "3 plan=paid,userkey=ling"}));
    ASSERT_TRUE(provider->Shutdown().ok());
  }
}

// An application's own connection whose first attempt fails, without being
// rejected, is told the user's context again when it is set again.
TEST(Provider, AReplacementThatFailsIsToldTheContextAgain) {
  FakeSource source;
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  options.wait_for_ready = 50ms;
  const auto send = [](FakeSource& s) {
    const SourceContext context = s.repository->CurrentContext();
    s.repository->NotifyFeatures(
        json::array({Feature("1", "who", 1, "STRING", context.header)}),
        FeatureSource::kFeatureHub, context.generation);
  };
  source.on_start = send;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("tofu")).ok());
  source.repository->NotifyFailure("stopped");
  ASSERT_TRUE(provider->Shutdown().ok());
  source.on_start = nullptr;  // it makes a request, which fails
  EXPECT_FALSE(provider->Init(Eating("char-siu")).ok());
  EXPECT_EQ(source.context_changes, 0);
  source.on_context = send;
  EXPECT_TRUE(provider->SetContext(Eating("char-siu")).ok());
  EXPECT_EQ(source.context_changes, 1);
  EXPECT_EQ(Read(*provider, "who", Eating("char-siu")),
            SnackHeader("char-siu"));
  ASSERT_TRUE(provider->Shutdown().ok());
}

// The user's plan changes while the connection is stopped, or was rejected
// before any features: the next one asks for the plan it is by then.
TEST(Provider, APlanThatChangesWhileStopped) {
  const auto with_plan = [](const std::string& plan) {
    return EvaluationContext::Builder()
        .WithTargetingKey("ling")
        .WithAttribute("plan", plan)
        .Build();
  };
  for (const bool fatal : {false, true}) {
    for (const std::string last : {"free", "paid"}) {
      SCOPED_TRACE(fatal);
      SCOPED_TRACE(last);
      std::atomic<int> status{fatal ? 403 : 200};
      TestServer server([&](const Request& request, int, TestServer::Reply& r) {
        r.Send(status, Body(json::array(
                           {Feature("1", "who", 1, "STRING",
                                    request.Header("x-featurehub"))})));
      });
      ProviderOptions options = PollingOptions(server, 20ms, kServerKey);
      options.wait_for_ready = 1s;
      const auto provider = Make(options);
      EXPECT_EQ(provider->Init(with_plan("free")).ok(), !fatal);
      status = 403;
      ASSERT_TRUE(Eventually([&] { return provider->connection_failed(); }));
      const size_t before = server.requests().size();
      for (const std::string plan : {std::string("paid"), last}) {
        const bool held = !fatal && plan == "free";
        EXPECT_EQ(provider->SetContext(with_plan(plan)).ok(), held);
        EXPECT_EQ(Read(*provider, "who", with_plan(plan)),
                  held ? "plan=free,userkey=ling" : "always wonder");
      }
      EXPECT_EQ(server.requests().size(), before);
      ASSERT_TRUE(provider->Shutdown().ok());
      status = 200;
      ASSERT_TRUE(provider->Init(with_plan(last)).ok());
      const std::string wire = "plan=" + last + ",userkey=ling";
      EXPECT_EQ(server.requests().at(before).Header("x-featurehub"), wire);
      EXPECT_EQ(Read(*provider, "who", with_plan(last)), wire);
      ASSERT_TRUE(provider->Shutdown().ok());
    }
  }
}

// An application's factory can hand out one connection of its own each time,
// and a new plan's features can have lower versions than the last one's.
TEST(Provider, StartsAfreshWithTheSameConnectionObject) {
  struct Connection {
    std::shared_ptr<FeatureRepository> repository;
    int starts = 0;
    int closes = 0;
    bool reject = false;
    void Send() {
      const SourceContext context = repository->CurrentContext();
      const bool paid = context.header == "plan=paid,userkey=ling";
      repository->NotifyFeatures(
          json::array({Feature("1", "pastry", paid ? 1 : 5, "STRING",
                               paid ? "tofu" : "char-siu")}),
          FeatureSource::kFeatureHub, context.generation);
    }
  };
  struct Handle : Transport {
    explicit Handle(std::shared_ptr<Connection> c) : connection(std::move(c)) {}
    void Start() override {
      ++connection->starts;
      if (connection->reject) {
        connection->repository->NotifyFailure("rejected");
      } else {
        connection->Send();
      }
    }
    void Close() override { ++connection->closes; }
    std::shared_ptr<Connection> connection;
  };
  const auto with_plan = [](const char* plan) {
    return EvaluationContext::Builder()
        .WithTargetingKey("ling")
        .WithAttribute("plan", plan)
        .Build();
  };
  for (const bool stopped : {true, false}) {
    for (const bool changed_while_running : {true, false}) {
      SCOPED_TRACE(stopped);
      SCOPED_TRACE(changed_while_running);
      const auto connection = std::make_shared<Connection>();
      ProviderOptions options;
      options.send_context = true;
      options.wait_for_ready = 300ms;
      options.log = [](LogLevel, std::string_view) {};
      options.transport_factory = [connection](const TransportTarget& target) {
        connection->repository = target.repository;
        return std::make_unique<Handle>(connection);
      };
      const auto provider = Make(options);
      EventLog log(*provider);
      ASSERT_TRUE(provider->Init(with_plan("free")).ok());
      EXPECT_EQ(Read(*provider, "pastry", with_plan("free")), "char-siu");
      std::vector<std::string> events = {"READY"};
      if (stopped) {
        connection->repository->NotifyFailure("stopped");
        events.push_back("STALE");
      }
      if (changed_while_running) {
        (void)provider->SetContext(with_plan("paid"));
      }
      ASSERT_TRUE(provider->Shutdown().ok());

      ASSERT_TRUE(provider->Init(with_plan("paid")).ok());
      EXPECT_EQ(connection->starts, 2);
      EXPECT_EQ(connection->closes, 1);
      EXPECT_FALSE(provider->connection_failed());
      EXPECT_EQ(Read(*provider, "pastry", with_plan("paid")), "tofu");
      connection->repository->NotifyFeature(
          Feature("1", "pastry", 2, "STRING", "juad"));
      EXPECT_EQ(Read(*provider, "pastry", with_plan("paid")), "juad");
      events.insert(events.end(), {"READY", "CHANGED pastry"});
      EXPECT_EQ(log.AtLeast(events.size()), events);

      // Stopped before it has any features: it is not STALE (again).
      connection->repository->NotifyFailure("stopped");
      ASSERT_TRUE(provider->Shutdown().ok());
      connection->reject = true;
      EXPECT_FALSE(provider->Init(with_plan("paid")).ok());
      events.insert(events.end(), {"STALE", "ERROR PROVIDER_FATAL"});
      EXPECT_EQ(log.AtLeast(events.size()), events);
      ASSERT_TRUE(provider->Shutdown().ok());
    }
  }
}

// Conformance passive-read-as-a-request-ends.
TEST(Provider, ReadingAsAPassivePollEndsMakesNoOther) {
  const auto with_plan = [](const char* plan) {
    return openfeature::EvaluationContext::Builder()
        .WithTargetingKey("ling")
        .WithAttribute("plan", plan)
        .Build();
  };
  for (const auto interval : {0ms, 400ms}) {
    std::vector<std::thread> runs;
    for (int run = 0; run < 4; ++run) {
      runs.emplace_back([&, interval] {
        TestServer server([](const Request&, int n, TestServer::Reply& r) {
          std::this_thread::sleep_for(5ms);
          r.Send(200, Body(json::array({Feature("1", "kwong", n, "NUMBER", n)})));
        });
        const auto provider = Make(PollingOptions(
            server, interval, kServerKey, ConnectMode::kPassivePolling));
        // Runs once the features can be read and before the request has ended.
        provider->AddEventListener(
            [](const ProviderEvent&) { std::this_thread::sleep_for(5ms); });
        int expected = 0;
        for (const char* const plan : {"free", "paid", "free", "paid"}) {
          const auto start = std::chrono::steady_clock::now();
          std::vector<std::thread> readers;
          for (int i = 0; i < 4; ++i) {
            readers.emplace_back([&] {
              while (std::chrono::steady_clock::now() - start < 60ms) {
                Read(*provider, "kwong", with_plan(plan));
              }
            });
          }
          if (expected == 0) {
            EXPECT_TRUE(provider->Init(with_plan(plan)).ok());
          }
          for (std::thread& reader : readers) reader.join();
          const int requests = server.request_count();
          // On a busy computer the interval may have passed again.
          if (interval == 0ms ||
              std::chrono::steady_clock::now() - start < interval) {
            EXPECT_EQ(requests, expected + 1);
          }
          expected = requests;
          // The next is asked for after the interval, when a poll is due too.
          std::this_thread::sleep_for(interval + 20ms);
        }
      });
    }
    for (std::thread& run : runs) run.join();
  }
}

// Features that arrive once the environment is stale make it ready, and stale.
TEST(Provider, LateFeaturesOfAStaleEnvironment) {
  FakeSource source;
  const auto provider = Make(FakeOptions(source));
  EventLog log(*provider);
  EXPECT_FALSE(provider->Init(User("ling")).ok());
  source.repository->MarkEnvironmentStale();
  source.repository->NotifyFeatures(
      json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
  EXPECT_THAT(log.events(), ElementsAre("ERROR GENERAL", "READY", "STALE"));
  EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
}

TEST(Provider, CustomTransport) {
  FakeSource source;
  const auto notify = [](FakeSource& s) {
    const SourceContext context = s.repository->CurrentContext();
    s.repository->NotifyFeatures(json::array({Feature("1", "who", 1, "STRING", context.header)}),
                                 FeatureSource::kFeatureHub, context.generation);
  };
  source.on_start = source.on_context = notify;
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  const auto provider = Make(options);
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  EXPECT_EQ(Read(*provider, "who", Eating("char-siu")), SnackHeader("char-siu"));
  EXPECT_EQ(Read(*provider, "who", Eating("mango")), SnackHeader("mango"));
  source.repository->NotifyFeature(Feature("1", "who", 2, "STRING", "pushed"));
  EXPECT_EQ(Read(*provider, "who", Eating("mango")), "pushed");
  source.repository->NotifyBye();
  EXPECT_EQ(Read(*provider, "who", Eating("mango")), "pushed");
  EXPECT_THAT(log.AtLeast(2), ElementsAre("READY", "CHANGED who"));
}

TEST(Provider, StoresComeBeforeTheConnection) {
  struct Store : FeatureStore {
    absl::Status Attach(const FeatureStoreTarget& target) override {
      target.repository->NotifyFeatures(json::array({Feature("s", "kwong", 0, "STRING", "stored"),
                                 Feature("t", "only-stored", 0, "STRING", "x")}),
                                FeatureSource::kStore);
      return absl::OkStatus();
    }
  };
  struct Broken : FeatureStore {
    absl::Status Attach(const FeatureStoreTarget&) override {
      throw std::runtime_error("juad");
    }
  };
  TestServer server([](const Request&, int, TestServer::Reply& r) {
    r.Wait(200ms);
    r.Send(200, Body(json::array({Feature("1", "kwong", 0, "STRING", "pastry")})));
  });
  ProviderOptions options =
      PollingOptions(server, 60s, kClientKey, ConnectMode::kPassivePolling);
  options.stores = {std::make_shared<Broken>(), std::make_shared<Store>()};
  const auto provider = Make(options);
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_EQ(Read(*provider, "kwong", User("ling")), "stored");
  ASSERT_TRUE(Eventually(
      [&] { return Read(*provider, "kwong", User("ling")) == "pastry"; }));
  EXPECT_EQ(Read(*provider, "only-stored", User("ling")), "always wonder");
  EXPECT_THAT(log.AtLeast(2), ElementsAre("READY", "CHANGED kwong only-stored"));
}

TEST(Provider, AskingAgainWhenOnlyAStoreHasAnswered) {
  struct Store : FeatureStore {
    absl::Status Attach(const FeatureStoreTarget& target) override {
      target.repository->NotifyFeatures(
          json::array({Feature("1", "kwong", 0, "STRING", "stored")}),
          FeatureSource::kStore);
      return absl::OkStatus();
    }
  };
  TestServer server([](const Request&, int n, TestServer::Reply& r) {
    n == 1 ? r.Send(500)
           : r.Send(200, Body(json::array(
                             {Feature("1", "kwong", 1, "STRING", "pastry")})));
  });
  ProviderOptions options = PollingOptions(server, 0ms, kServerKey);
  options.stores = {std::make_shared<Store>()};
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  ASSERT_TRUE(Eventually([&] { return server.request_count() == 1; }));
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(Read(*provider, "kwong", Eating("char-siu")), "stored");
  EXPECT_TRUE(provider->SetContext(Eating("char-siu")).ok());
  EXPECT_TRUE(Eventually(
      [&] { return Read(*provider, "kwong", Eating("char-siu")) == "pastry"; }));
  EXPECT_EQ(server.request_count(), 2);
}

// Conformance transport-context-again: only the connection in use counts, and
// an empty set is an answer.
TEST(Provider, AskingAgainAfterAReplacement) {
  struct Store : FeatureStore {
    absl::Status Attach(const FeatureStoreTarget& target) override {
      target.repository->NotifyFeatures(
          json::array({Feature("1", "kwong", 0, "STRING", "stored")}),
          FeatureSource::kStore);
      return absl::OkStatus();
    }
  };
  TestServer server([](const Request&, int n, TestServer::Reply& r) {
    if (n == 1) return r.Send(200, Body(json::array()));
    n == 2 ? r.Send(503) : r.Send(200, Body(json::array()));
  });
  ProviderOptions options = PollingOptions(server, 0ms, kServerKey);
  options.stores = {std::make_shared<Store>()};
  const auto provider = Make(options);
  const auto same_again = [&] {
    EXPECT_TRUE(provider->SetContext(Eating("char-siu")).ok());
    std::this_thread::sleep_for(100ms);
    return server.request_count();
  };
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  ASSERT_TRUE(Eventually([&] {
    return Read(*provider, "kwong", Eating("char-siu")) == "always wonder";
  }));
  EXPECT_EQ(same_again(), 1);
  ASSERT_TRUE(provider->Shutdown().ok());
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  ASSERT_TRUE(Eventually([&] { return server.request_count() == 2; }));
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(Read(*provider, "kwong", Eating("char-siu")), "stored");
  EXPECT_EQ(same_again(), 3);
  EXPECT_EQ(Read(*provider, "kwong", Eating("char-siu")), "always wonder");
  EXPECT_EQ(same_again(), 3);
}

// Conformance listeners-still-true: a provider hears that its connection has
// failed, and says so, while an application's own listener is blocked.
TEST(Provider, HearsOfChangesWhileAListenerIsBlocked) {
  FakeSource source;
  source.on_start = [](FakeSource& s) {
    s.repository->NotifyFeatures(
        json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
  };
  std::atomic<bool> blocked{false};
  std::atomic<bool> release{false};
  ProviderOptions options = FakeOptions(source);
  const auto make = options.transport_factory;
  options.transport_factory = [&](const TransportTarget& target) {
    target.repository->AddFeaturesChangedListener([&](const auto&) {
      blocked = true;
      EXPECT_TRUE(Eventually([&] { return release.load(); }));
    });
    return make(target);
  };
  const auto provider = Make(options);
  EventLog log(*provider);
  std::atomic<int> failures{0};
  provider->AddConnectionEventListener([&](ConnectionEvent) { ++failures; });
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  std::thread update([&] {
    source.repository->NotifyFeature(
        Feature("1", "kwong", 2, "STRING", "char-siu"));
  });
  ASSERT_TRUE(Eventually([&] { return blocked.load(); }));
  std::thread failure([&] { source.repository->NotifyFailure("rejected"); });
  const auto start = std::chrono::steady_clock::now();
  EXPECT_THAT(log.AtLeast(3), ElementsAre("READY", "CHANGED kwong", "STALE"));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
  EXPECT_EQ(failures, 1);
  release = true;
  update.join();
  failure.join();
}

// The same for one that was not ready in time, which then closes its stores.
TEST(Provider, FailsForGoodWhileAListenerIsBlocked) {
  for (const bool on_the_provider : {false, true}) {
    SCOPED_TRACE(on_the_provider);
    struct Store : FeatureStore {
      absl::Status Attach(const FeatureStoreTarget&) override {
        return absl::OkStatus();
      }
      void Close() override { closed = true; }
      std::atomic<bool> closed{false};
    };
    FakeSource source;
    const auto store = std::make_shared<Store>();
    std::atomic<bool> blocked{false};
    std::atomic<bool> release{false};
    ProviderOptions options = FakeOptions(source);
    const auto block = [&](ConnectionEvent) {
      blocked = true;
      EXPECT_TRUE(Eventually([&] { return release.load(); }));
    };
    options.wait_for_ready = 10ms;
    options.stores = {store};
    const auto make = options.transport_factory;
    options.transport_factory = [&](const TransportTarget& target) {
      if (!on_the_provider) target.repository->AddConnectionEventListener(block);
      return make(target);
    };
    const auto provider = Make(options);
    EventLog log(*provider);
    if (on_the_provider) provider->AddConnectionEventListener(block);
    EXPECT_FALSE(provider->Init(User("ling")).ok());
    std::thread stale([&] { source.repository->MarkEnvironmentStale(); });
    ASSERT_TRUE(Eventually([&] { return blocked.load(); }));
    std::thread failure([&] { source.repository->NotifyFailure("rejected"); });
    EXPECT_TRUE(Eventually([&] { return store->closed.load(); }));
    if (!on_the_provider) {
      EXPECT_THAT(log.AtLeast(2),
                  ElementsAre("ERROR GENERAL", "ERROR PROVIDER_FATAL"));
    }
    EXPECT_FALSE(release);
    release = true;
    stale.join();
    failure.join();
  }
}

// Putting off telling one provider's listeners does not put off another's.
TEST(Provider, AnotherProvidersListenersAreToldMeanwhile) {
  FakeSource other_source;
  other_source.on_start = [](FakeSource& s) {
    s.repository->NotifyFeatures(json::array());
  };
  const auto other = Make(FakeOptions(other_source));
  EventLog log(*other);
  ASSERT_TRUE(other->Init(User("ling")).ok());
  FakeSource source;
  bool told = false;
  source.on_start = [&](FakeSource& s) {
    other_source.repository->NotifyFailure("rejected");
    told = other_source.repository->connection_failed() &&
           log.events().size() == 2;
    s.repository->NotifyFeatures(json::array());
  };
  const auto provider = Make(FakeOptions(source));
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_TRUE(told);
}

// A listener that replaces the connection several times leaves the newest open.
TEST(Provider, ReplacedSeveralTimesFromAListener) {
  struct Custom : Transport {
    Custom(int n, std::shared_ptr<FeatureRepository> r, std::set<int>* o)
        : number(n), repository(std::move(r)), open(o) {
      open->insert(number);
    }
    void Start() override {
      repository->NotifyFeatures(json::array(
          {Feature("1", "kwong", 1, "STRING", std::to_string(number))}));
      if (number < 4) repository->NotifyFailure("rejected");
    }
    void Close() override { open->erase(number); }
    const int number;
    std::shared_ptr<FeatureRepository> repository;
    std::set<int>* open;
  };
  for (const int at_once : {1, 3}) {
    SCOPED_TRACE(at_once);
    int made = 0;
    std::set<int> open;
    ProviderOptions options;
    options.log = [](LogLevel, std::string_view) {};
    options.transport_factory = [&](const TransportTarget& target) {
      return std::make_unique<Custom>(++made, target.repository, &open);
    };
    const auto provider = Make(options);
    provider->AddConnectionEventListener([&](ConnectionEvent) {
      for (int i = 0; i < at_once && made < 4; ++i) {
        EXPECT_TRUE(provider->Shutdown().ok());
        EXPECT_TRUE(provider->Init(User("ling")).ok());
      }
    });
    (void)provider->Init(User("ling"));
    EXPECT_EQ(made, 4);
    EXPECT_EQ(open, std::set<int>{4});
    EXPECT_FALSE(provider->connection_failed());
    EXPECT_EQ(Read(*provider, "kwong", User("ling")), "4");
    ASSERT_TRUE(provider->Shutdown().ok());
    EXPECT_TRUE(open.empty());
  }
}

// A listener can hold the last reference to the provider, so letting the
// listener go closes the provider, which needs the locks.
TEST(Provider, AListenerThatHoldsTheLastReference) {
  enum Kind { kEvent, kConnection, kRepository };
  for (const Kind kind : {kEvent, kConnection, kRepository}) {
    for (const bool while_told : {false, true}) {
      SCOPED_TRACE(kind);
      SCOPED_TRACE(while_told);
      struct State {
        FakeSource source;
        std::atomic<bool> finished{false};
        std::function<void()> remove;
      };
      const auto state = std::make_shared<State>();
      state->source.on_start = [](FakeSource& s) {
        s.repository->NotifyFeatures(json::array());
      };
      std::thread([state, kind, while_told] {
        std::shared_ptr<FeatureHubProvider> provider =
            Make(FakeOptions(state->source));
        EXPECT_TRUE(provider->Init(User("ling")).ok());
        FeatureHubProvider* const raw = provider.get();
        const std::shared_ptr<FeatureRepository> repository =
            state->source.repository;
        {
          // One that is told removes itself: the call is then what holds it.
          const auto listener = [provider, state, while_told](const auto&) {
            if (while_told) std::exchange(state->remove, nullptr)();
          };
          if (kind == kEvent) {
            const int id = raw->AddEventListener(listener);
            state->remove = [raw, id] { raw->RemoveEventListener(id); };
          } else if (kind == kConnection) {
            const int id = raw->AddConnectionEventListener(listener);
            state->remove = [raw, id] {
              raw->RemoveConnectionEventListener(id);
            };
          } else {
            const int id = repository->AddConnectionEventListener(listener);
            state->remove = [repository, id] { repository->RemoveListener(id); };
          }
        }
        provider.reset();  // only the listener has it now
        EXPECT_FALSE(state->source.closed);
        if (while_told) {
          repository->NotifyFailure("rejected");
        } else {
          std::exchange(state->remove, nullptr)();
        }
        EXPECT_TRUE(state->source.closed);
        state->finished = true;
      }).detach();
      EXPECT_TRUE(Eventually([&] { return state->finished.load(); }));
    }
  }
}

// A full set and then an error is an answer.
TEST(Provider, AConnectionThatAnswersAndThenThrows) {
  FakeSource source;
  const auto send = [](FakeSource& s) {
    s.repository->NotifyFeatures(
        json::array({Feature("1", "kwong", 1, "STRING",
                             s.repository->CurrentContext().header)}));
  };
  source.on_start = send;
  source.on_context = [&](FakeSource& s) {
    send(s);
    throw std::runtime_error("too much tofu");
  };
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  for (int i = 0; i < 2; ++i) {
    EXPECT_TRUE(provider->SetContext(Eating("tofu")).ok());
    EXPECT_EQ(Read(*provider, "kwong", Eating("tofu")), SnackHeader("tofu"));
    EXPECT_EQ(source.context_changes, 1);
  }
}

// Conformance context-changed-by-a-listener: one that is told of a change of
// the user's plan changes it again at once. The first change does not carry on.
TEST(Provider, AListenerThatChangesTheContextAgain) {
  const auto with_plan = [](const char* plan) {
    return EvaluationContext::Builder()
        .WithTargetingKey("ling")
        .WithAttribute("plan", plan)
        .Build();
  };
  enum Way { kActive, kPassive, kStreaming, kOwn };
  enum Again { kSet, kSetOnAnotherThread, kRead };
  for (const Way way : {kActive, kPassive, kStreaming, kOwn}) {
    for (const bool by_reading : {false, true}) {
      for (const Again again : {kSet, kSetOnAnotherThread, kRead}) {
        SCOPED_TRACE(way);
        SCOPED_TRACE(by_reading);
        SCOPED_TRACE(again);
        struct Own : Transport {
          explicit Own(std::shared_ptr<FeatureRepository> r,
                       std::vector<std::string>* t)
              : repository(std::move(r)), told(t) {}
          void Start() override { ContextChanged(); }
          void ContextChanged() override {
            const SourceContext context = repository->CurrentContext();
            told->push_back(context.header);
            Close();
            answer = std::thread([r = repository, context] {
              std::this_thread::sleep_for(50ms);
              r->NotifyFeatures(json::array({Feature("1", "who", 1, "STRING",
                                                     context.header)}),
                                FeatureSource::kFeatureHub, context.generation);
            });
          }
          void Close() override {
            if (answer.joinable()) answer.join();
          }
          std::thread answer;
          std::shared_ptr<FeatureRepository> repository;
          std::vector<std::string>* told;
        };
        TestServer server([&](const Request& request, int, TestServer::Reply& r) {
          const json features = json::array({Feature(
              "1", "who", 1, "STRING", request.Header("x-featurehub"))});
          if (way != kStreaming) return r.Send(200, Body(features));
          r.Stream();
          r.Event("features", features.dump());
          r.Hang();
        });
        std::vector<std::string> told;
        ProviderOptions options =
            way == kStreaming
                ? OptionsFor(server, kServerKey)
                : PollingOptions(server, 60s, kServerKey,
                                 way == kPassive ? ConnectMode::kPassivePolling
                                                 : ConnectMode::kActivePolling);
        options.send_context = true;
        options.wait_for_ready = 5s;
        FeatureHubProvider* provider = nullptr;
        std::vector<std::string> heard;
        int stale = 0;
        options.transport_factory =
            [&](const TransportTarget& target) -> std::unique_ptr<Transport> {
          const auto repository = target.repository;
          repository->AddReadinessListener([&](Readiness readiness) {
            if (readiness != Readiness::kStale || stale++ > 0) return;
            const auto change = [&] {
              if (again == kRead) {
                EXPECT_EQ(Read(*provider, "who", with_plan("gold")),
                          "plan=gold,userkey=ling");
                return;
              }
              EXPECT_TRUE(provider->SetContext(with_plan("gold")).ok());
            };
            again == kSetOnAnotherThread ? std::thread(change).join() : change();
          });
          repository->AddReadinessListener(
              [&heard, r = repository.get()](Readiness) {
                heard.push_back(r->CurrentContext().header);
              });
          if (way == kOwn) return std::make_unique<Own>(repository, &told);
          if (way == kStreaming) {
            return std::make_unique<internal::StreamingTransport>(target);
          }
          return std::make_unique<internal::PollingTransport>(target);
        };
        const auto owner = Make(options);
        provider = owner.get();
        ASSERT_TRUE(owner->Init(with_plan("free")).ok());
        // Nothing is still being told of the start, on another thread.
        std::this_thread::sleep_for(50ms);
        if (by_reading) {
          EXPECT_EQ(Read(*owner, "who", with_plan("paid")), "always wonder");
        } else {
          EXPECT_TRUE(owner->SetContext(with_plan("paid")).ok());
        }
        const std::string gold = "plan=gold,userkey=ling";
        EXPECT_EQ(Read(*owner, "who", with_plan("gold")), gold);
        std::this_thread::sleep_for(50ms);
        if (way != kOwn) {
          for (const Request& request : server.requests()) {
            told.push_back(request.Header("x-featurehub"));
          }
        }
        EXPECT_EQ(told.back(), gold);
        EXPECT_EQ(std::count(told.begin(), told.end(), gold), 1);
        EXPECT_LE(told.size(), 3);
        EXPECT_EQ(stale, 1);
        EXPECT_EQ(heard.back(), gold);
        ASSERT_TRUE(owner->Shutdown().ok());
      }
    }
  }
}

// Conformance single-context: FeatureHub never answers for one plan, and the
// next one still has a request, and all of wait_for_ready.
TEST(Provider, AContextHasAWaitOfItsOwn) {
  enum Way { kActive, kPassive, kStreaming };
  for (const Way way : {kActive, kPassive, kStreaming}) {
    for (const bool set : {false, true}) {
      SCOPED_TRACE(way);
      SCOPED_TRACE(set);
      TestServer server([&](const Request& request, int, TestServer::Reply& r) {
        const std::string context = request.Header("x-featurehub");
        if (context == SnackHeader("char-siu")) return r.Hang();
        if (context == SnackHeader("pastry")) r.Wait(700ms);
        const json features =
            json::array({Feature("1", "who", 1, "STRING", context)});
        if (way != kStreaming) return r.Send(200, Body(features));
        r.Stream();
        r.Event("features", features.dump());
        r.Hang();
      });
      ProviderOptions options =
          way == kStreaming
              ? OptionsFor(server, kServerKey)
              : PollingOptions(server, 60s, kServerKey,
                               way == kPassive ? ConnectMode::kPassivePolling
                                               : ConnectMode::kActivePolling);
      options.wait_for_ready = 1s;
      const auto provider = Make(options);
      ASSERT_TRUE(provider->Init(Eating("tofu")).ok());
      const auto start = std::chrono::steady_clock::now();
      std::thread unanswered([&] {
        const auto details = *provider->GetStringEvaluation(
            "who", "always wonder", Eating("char-siu"));
        EXPECT_EQ(details->GetValue(), "always wonder");
        EXPECT_EQ(details->GetErrorCode(), ErrorCode::kProviderNotReady);
        const auto took = std::chrono::steady_clock::now() - start;
        EXPECT_GE(took, 950ms);
        EXPECT_LT(took, 1600ms);
      });
      std::this_thread::sleep_for(100ms);
      std::vector<std::thread> next;
      for (int i = 0; i < 2; ++i) {
        next.emplace_back([&, i] {
          if (set && i == 0) {
            EXPECT_TRUE(provider->SetContext(Eating("pastry")).ok());
          } else {
            EXPECT_EQ(Read(*provider, "who", Eating("pastry")),
                      SnackHeader("pastry"));
          }
        });
      }
      unanswered.join();
      for (std::thread& thread : next) thread.join();
      std::vector<std::string> asked;
      for (const Request& request : server.requests()) {
        asked.push_back(request.Header("x-featurehub"));
      }
      EXPECT_THAT(asked, ElementsAre(SnackHeader("tofu"), SnackHeader("char-siu"),
                                     SnackHeader("pastry")));
    }
  }
}

// Initialising again waits for wait_for_ready in all, for its turn too.
TEST(Provider, InitialisingAgainHasOneWait) {
  FakeSource source;
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  options.wait_for_ready = 500ms;
  const auto provider = Make(options);
  EXPECT_FALSE(provider->Init(Eating("tofu")).ok());
  std::thread reads([&] {
    EXPECT_EQ(Read(*provider, "who", Eating("char-siu")), "always wonder");
  });
  std::this_thread::sleep_for(200ms);
  const auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(provider->Init(Eating("pastry")).ok());
  EXPECT_LT(std::chrono::steady_clock::now() - start, 750ms);
  reads.join();
}

// Conformance context-changed-by-a-listener: a listener told of one plan's
// features starts reading a flag for another.
TEST(Provider, AReadOvertakenByAListenersHasNoOtherContextsValue) {
  FakeSource source;
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  options.wait_for_ready = 5s;
  std::atomic<int> version{0};
  const auto send = [&version](FakeSource& s) {
    const SourceContext context = s.repository->CurrentContext();
    s.repository->NotifyFeatures(
        json::array({Feature("1", "who", ++version, "STRING", context.header)}),
        FeatureSource::kFeatureHub, context.generation);
  };
  source.on_start = send;
  source.on_context = send;
  const auto provider = Make(options);
  for (const bool set : {false, true}) {
    ASSERT_TRUE(provider->Init(Eating("tofu")).ok());
    std::mutex mutex;
    std::vector<std::thread> started;
    std::atomic<bool> armed{false};
    source.repository->AddReadinessListener([&](Readiness) {
      if (!armed.exchange(false)) return;
      const std::lock_guard<std::mutex> lock(mutex);
      started.emplace_back([&] {
        if (set) EXPECT_TRUE(provider->SetContext(Eating("gold")).ok());
        EXPECT_EQ(Read(*provider, "who", Eating("gold")), SnackHeader("gold"));
      });
    });
    for (int i = 0; i < 200; ++i) {
      armed = true;
      std::vector<std::thread> readers;
      for (int reader = 0; reader < 3; ++reader) {
        readers.emplace_back([&] {
          const auto details = *provider->GetStringEvaluation(
              "who", "always wonder", Eating("paid"));
          if (details->GetValue() == SnackHeader("paid")) return;
          EXPECT_EQ(details->GetValue(), "always wonder");
          EXPECT_EQ(details->GetErrorCode(), ErrorCode::kProviderNotReady);
        });
      }
      for (std::thread& reader : readers) reader.join();
      const std::lock_guard<std::mutex> lock(mutex);
      for (std::thread& thread : started) thread.join();
      started.clear();
    }
    ASSERT_TRUE(provider->Shutdown().ok());
  }
}

// What a listener asks for on the thread that tells it does not wait for that
// thread, though others are waiting for the same context by then.
TEST(Provider, AListenersReadDoesNotWaitForThoseQueued) {
  for (const bool set : {false, true}) {
    FakeSource source;
    ProviderOptions options = FakeOptions(source);
    options.send_context = true;
    options.wait_for_ready = 3s;
    const auto send = [](FakeSource& s) {
      const SourceContext context = s.repository->CurrentContext();
      s.repository->NotifyFeatures(
          json::array({Feature("1", "who", 1, "STRING", context.header)}),
          FeatureSource::kFeatureHub, context.generation);
    };
    source.on_start = send;
    source.on_context = send;
    const auto provider = Make(options);
    ASSERT_TRUE(provider->Init(Eating("tofu")).ok());
    std::thread queued;
    source.repository->AddReadinessListener([&](Readiness) {
      if (queued.joinable()) return;
      queued = std::thread([&] {
        EXPECT_EQ(Read(*provider, "who", Eating("pastry")),
                  SnackHeader("pastry"));
      });
      std::this_thread::sleep_for(100ms);
      if (set) EXPECT_TRUE(provider->SetContext(Eating("pastry")).ok());
      EXPECT_EQ(Read(*provider, "who", Eating("pastry")), SnackHeader("pastry"));
    });
    const auto start = std::chrono::steady_clock::now();
    const std::string value = Read(*provider, "who", Eating("char-siu"));
    EXPECT_TRUE(value == "always wonder" || value == SnackHeader("char-siu"));
    queued.join();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
  }
}

// It is not to wait for that read, but one that does is not stuck for good.
TEST(Provider, AListenerThatWaitsForAnotherContextsRead) {
  FakeSource source;
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  const auto send = [](FakeSource& s) {
    const SourceContext context = s.repository->CurrentContext();
    s.repository->NotifyFeatures(
        json::array({Feature("1", "who", 1, "STRING", context.header)}),
        FeatureSource::kFeatureHub, context.generation);
  };
  source.on_start = send;
  source.on_context = send;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("tofu")).ok());
  bool told = false;
  source.repository->AddReadinessListener([&](Readiness) {
    if (std::exchange(told, true)) return;
    std::thread([&] {
      EXPECT_EQ(Read(*provider, "who", Eating("pastry")),
                SnackHeader("pastry"));
    }).join();
  });
  const auto start = std::chrono::steady_clock::now();
  const std::string value = Read(*provider, "who", Eating("char-siu"));
  EXPECT_TRUE(value == "always wonder" || value == SnackHeader("char-siu"))
      << value;
  EXPECT_TRUE(told);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 4s);
}

// An interceptor is the application's: nothing waits for what it does.
TEST(Provider, AnInterceptorThatReadsAFlag) {
  struct Reads : ValueInterceptor {
    std::optional<json> Intercept(const FeatureState& feature) override {
      if (feature.key != "who") return std::nullopt;
      std::string value;
      std::thread([&] {
        value = Read(*provider, "kwong", Eating("pastry"));
      }).join();
      return value + Read(*provider, "kwong", Eating("pastry"));
    }
    FeatureHubProvider* provider = nullptr;
  };
  FakeSource source;
  const auto send = [](FakeSource& s) {
    s.repository->NotifyFeatures(
        json::array({Feature("1", "who", 1, "STRING", "tofu"),
                     Feature("2", "kwong", 1, "STRING",
                             s.repository->CurrentContext().header)}));
  };
  source.on_start = send;
  source.on_context = send;
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  const auto reads = std::make_shared<Reads>();
  options.interceptors = {reads};
  const auto provider = Make(options);
  reads->provider = provider.get();
  ASSERT_TRUE(provider->Init(Eating("tofu")).ok());
  EXPECT_EQ(Read(*provider, "who", Eating("tofu")),
            SnackHeader("pastry") + SnackHeader("pastry"));
}

// Conformance listeners-still-true: what the application supplied has another
// thread use the provider as it is closed, or let go of.
TEST(Provider, ClosingWhatUsesTheProvider) {
  struct State {
    FeatureHubProvider* provider = nullptr;
    std::shared_ptr<FeatureRepository> repository;
    std::atomic<int> uses{0};
    void Use() {
      auto finished = std::make_shared<std::atomic<bool>>(false);
      std::thread([this, finished] {
        Read(*provider, "who", Eating("tofu"));
        provider->SetContext(Eating("pastry")).IgnoreError();
        provider->RemoveEventListener(provider->AddEventListener([](auto&) {}));
        *finished = true;
      }).detach();
      EXPECT_TRUE(Eventually([&] { return finished->load(); }));
      ++uses;
    }
  };
  struct Store : FeatureStore {
    explicit Store(State* s) : state(s) {}
    absl::Status Attach(const FeatureStoreTarget&) override {
      return absl::OkStatus();
    }
    void Close() override { state->Use(); }
    State* state;
  };
  struct Connection : Transport {
    explicit Connection(State* s) : state(s) {}
    ~Connection() override { state->Use(); }
    void Start() override {
      state->repository->NotifyFeatures(json::array());
    }
    void Close() override { state->Use(); }
    State* state;
  };
  for (const bool rejected : {false, true}) {
    SCOPED_TRACE(rejected);
    State state;
    ProviderOptions options;
    options.log = [](LogLevel, std::string_view) {};
    options.send_context = true;
    options.wait_for_ready = 300ms;
    options.stores = {std::make_shared<Store>(&state)};
    options.transport_factory =
        [&](const TransportTarget& target) -> std::unique_ptr<Transport> {
      state.repository = target.repository;
      auto made = std::make_unique<Connection>(&state);
      if (rejected) target.repository->NotifyFailure("rejected");
      return made;
    };
    const auto provider = Make(options);
    state.provider = provider.get();
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(provider->Init(Eating("tofu")).ok(), !rejected);
    ASSERT_TRUE(provider->Shutdown().ok());
    EXPECT_GE(state.uses, 3);
    EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
  }
}

// Conformance listeners-still-true: it is told no more, though more has
// happened by then.
TEST(Provider, AListenerThatRemovesItself) {
  enum Kind { kEvent, kConnection, kRepositoryConnection, kFeatures };
  for (const Kind kind :
       {kEvent, kConnection, kRepositoryConnection, kFeatures}) {
    SCOPED_TRACE(kind);
    FakeSource source;
    source.on_start = [](FakeSource& s) {
      s.repository->NotifyFeatures(json::array());
    };
    const auto provider = Make(FakeOptions(source));
    ASSERT_TRUE(provider->Init(User("ling")).ok());
    FeatureRepository& repository = *source.repository;
    int told = 0;
    int id = 0;
    const auto listener = [&](const auto&) {
      if (told++ > 0) return;
      // These wait for this call to end.
      repository.NotifyFeature(Feature("1", "uni", 1, "STRING", "tofu"));
      repository.NotifyFeature(Feature("2", "tofu", 1, "STRING", "uni"));
      repository.MarkEnvironmentStale();
      repository.NotifyFailure("rejected");
      kind == kEvent        ? provider->RemoveEventListener(id)
      : kind == kConnection ? provider->RemoveConnectionEventListener(id)
                            : repository.RemoveListener(id);
    };
    if (kind == kEvent) id = provider->AddEventListener(listener);
    if (kind == kConnection) id = provider->AddConnectionEventListener(listener);
    if (kind == kRepositoryConnection) {
      id = repository.AddConnectionEventListener(listener);
    }
    if (kind == kFeatures) id = repository.AddFeaturesChangedListener(listener);
    repository.NotifyFeature(Feature("3", "chago", 1, "STRING", "fiona"));
    repository.MarkEnvironmentStale();
    EXPECT_EQ(told, 1);
  }
}

// Conformance listeners-still-true: everything is closed once, though one fails
// to close, or shuts the provider down itself.
TEST(Provider, ClosesEverythingOnce) {
  enum Fault { kThrows, kShutsDown };
  struct State {
    void Close(int which) {
      ++closed[which];
      if (which == 2) return;
      if (fault == kThrows) throw std::runtime_error("cannot close");
      provider->Shutdown().IgnoreError();
    }
    Fault fault;
    FeatureHubProvider* provider = nullptr;
    std::array<int, 3> closed{};
  };
  struct Store : FeatureStore {
    Store(State* s, int n) : state(s), number(n) {}
    absl::Status Attach(const FeatureStoreTarget&) override {
      return absl::OkStatus();
    }
    void Close() override { state->Close(number); }
    State* state;
    int number;
  };
  struct Connection : Transport {
    explicit Connection(State* s) : state(s) {}
    void Start() override {}
    void Close() override { state->Close(0); }
    State* state;
  };
  for (const Fault fault : {kThrows, kShutsDown}) {
    // Init closes the stores of one that is rejected at once. One rejected
    // later does so as it is told.
    for (const int rejected : {0, 1, 2}) {
      for (const bool destroyed : {false, true}) {
        SCOPED_TRACE(fault);
        SCOPED_TRACE(rejected);
        SCOPED_TRACE(destroyed);
        State state;
        state.fault = fault;
        std::atomic<int> errors{0};
        std::shared_ptr<FeatureRepository> repository;
        ProviderOptions options;
        options.log = [&](LogLevel level, std::string_view message) {
          errors += level == LogLevel::kError &&
                    absl::StrContains(message, "cannot close");
        };
        options.wait_for_ready = 50ms;
        options.stores = {std::make_shared<Store>(&state, 1),
                          std::make_shared<Store>(&state, 2)};
        options.transport_factory = [&](const TransportTarget& target) {
          repository = target.repository;
          if (rejected == 0) repository->NotifyFeatures(json::array());
          if (rejected == 1) repository->NotifyFailure("rejected");
          return std::make_unique<Connection>(&state);
        };
        auto provider = Make(options);
        state.provider = provider.get();
        EXPECT_EQ(provider->Init(User("ling")).ok(), rejected == 0);
        if (rejected == 2) repository->NotifyFailure("rejected");
        if (!destroyed) ASSERT_TRUE(provider->Shutdown().ok());
        provider.reset();
        EXPECT_THAT(state.closed, ElementsAre(1, 1, 1));
        EXPECT_EQ(errors, fault == kThrows ? 2 : 0);
      }
    }
  }
}

// One that is closed as it is being attached is attached by the time that ends.
TEST(Provider, AStoreAttachedAsTheProviderShutsDown) {
  struct Store : FeatureStore {
    absl::Status Attach(const FeatureStoreTarget&) override {
      provider->Shutdown().IgnoreError();
      attached = true;
      return status;
    }
    void Close() override { attached = false; }
    FeatureHubProvider* provider = nullptr;
    absl::Status status;
    bool attached = false;
  };
  for (const bool fails : {false, true}) {
    FakeSource source;
    ProviderOptions options = FakeOptions(source);
    const auto store = std::make_shared<Store>();
    if (fails) store->status = absl::UnavailableError("chago");
    options.stores = {store};
    const auto provider = Make(options);
    store->provider = provider.get();
    EXPECT_FALSE(provider->Init(User("ling")).ok());
    EXPECT_EQ(store->attached, fails);
  }
}

// may_hold_up allows these to hang, if the documentation says so. None does: a
// read as the provider starts does not wait for it.
TEST(Provider, WhatStartsItCanWaitForAnotherThreadsRead) {
  for (const bool send_context : {false, true}) {
    struct Store : FeatureStore {
      absl::Status Attach(const FeatureStoreTarget&) override {
        read();
        return absl::OkStatus();
      }
      std::function<void()> read;
    };
    FakeSource source;
    source.on_start = [](FakeSource& s) {
      s.repository->NotifyFeatures(json::array());
    };
    ProviderOptions options = FakeOptions(source);
    options.send_context = send_context;
    options.wait_for_ready = 5s;
    FeatureHubProvider* provider = nullptr;
    int reads = 0;
    const auto store = std::make_shared<Store>();
    store->read = [&] {
      std::thread([&] {
        EXPECT_EQ(Read(*provider, "who", Eating("tofu")), "always wonder");
        ++reads;
      }).join();
    };
    options.stores = {store};
    options.transport_factory = [&, make = options.transport_factory](
                                    const TransportTarget& target) {
      store->read();
      return make(target);
    };
    const auto owner = Make(options);
    provider = owner.get();
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(owner->Init(Eating("tofu")).ok());
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
    EXPECT_EQ(reads, 2);
  }
}

// A connection of the application's own may change the plan as it is told of
// one, or start a read for another.
TEST(Provider, AConnectionThatChangesTheContextAgain) {
  for (const bool by_reading : {false, true}) {
    SCOPED_TRACE(by_reading);
    FakeSource source;
    std::vector<std::string> told;
    FeatureHubProvider* provider = nullptr;
    const auto send = [](FakeSource& s) {
      const SourceContext context = s.repository->CurrentContext();
      s.repository->NotifyFeatures(
          json::array({Feature("1", "who", 1, "STRING", context.header)}),
          FeatureSource::kFeatureHub, context.generation);
    };
    source.on_start = send;
    source.on_context = [&](FakeSource& s) {
      const std::string context = s.repository->CurrentContext().header;
      told.push_back(context);
      if (context == SnackHeader("gold")) return send(s);
      if (by_reading) {
        EXPECT_EQ(Read(*provider, "who", Eating("gold")), SnackHeader("gold"));
      } else {
        EXPECT_TRUE(provider->SetContext(Eating("gold")).ok());
      }
    };
    ProviderOptions options = FakeOptions(source);
    options.send_context = true;
    options.wait_for_ready = 2s;
    const auto owner = Make(options);
    provider = owner.get();
    ASSERT_TRUE(owner->Init(Eating("tofu")).ok());
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(owner->SetContext(Eating("paid")).ok());
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
    EXPECT_THAT(told, ElementsAre(SnackHeader("paid"), SnackHeader("gold")));
    EXPECT_EQ(Read(*owner, "who", Eating("gold")), SnackHeader("gold"));
    EXPECT_EQ(told.size(), 2);
  }
}

// Conformance own_wait: reads of one plan share a request whatever else is
// queued, but the last plan the application sets is the last requested.
TEST(Provider, TheLastContextSetIsTheLastRequested) {
  for (const bool first_is_waited_for : {false, true}) {
    SCOPED_TRACE(first_is_waited_for);
    FakeSource source;
    std::mutex mutex;
    std::vector<std::string> told;
    source.on_start = [](FakeSource& s) {
      s.repository->NotifyFeatures(json::array());
    };
    source.on_context = [&](FakeSource& s) {
      const SourceContext context = s.repository->CurrentContext();
      const std::lock_guard<std::mutex> lock(mutex);
      told.push_back(context.header);
      if (told.size() == 1) return;  // the first is not answered
      s.repository->NotifyFeatures(
          json::array({Feature("1", "who", 1, "STRING", context.header)}),
          FeatureSource::kFeatureHub, context.generation);
    };
    ProviderOptions options = FakeOptions(source);
    options.send_context = true;
    options.wait_for_ready = 700ms;
    const auto provider = Make(options);
    ASSERT_TRUE(provider->Init(Eating("tofu")).ok());
    std::vector<std::thread> threads;
    const auto start = [&](auto call) {
      threads.emplace_back(call);
      std::this_thread::sleep_for(50ms);
    };
    if (!first_is_waited_for) {
      start([&] { Read(*provider, "who", Eating("char-siu")); });
    }
    start([&] { provider->SetContext(Eating("paid")).IgnoreError(); });
    start([&] { EXPECT_TRUE(provider->SetContext(Eating("gold")).ok()); });
    start([&] { EXPECT_TRUE(provider->SetContext(Eating("paid")).ok()); });
    for (std::thread& thread : threads) thread.join();
    EXPECT_EQ(source.repository->CurrentContext().header, SnackHeader("paid"));
    EXPECT_EQ(told.back(), SnackHeader("paid"));
  }
}

// Conformance context-changed-by-a-listener: one changes the plan straight back,
// or reads a flag for the plan it was.
TEST(Provider, AListenerThatChangesTheContextBack) {
  enum Way { kActive, kPassive, kStreaming, kOwn };
  enum Back { kSet, kSetOnAnotherThread, kRead };
  for (const Way way : {kActive, kPassive, kStreaming, kOwn}) {
    for (const Back back : {kSet, kSetOnAnotherThread, kRead}) {
      for (const bool by_reading : {false, true}) {
        SCOPED_TRACE(way);
        SCOPED_TRACE(back);
        SCOPED_TRACE(by_reading);
        std::atomic<int> version{0};
        // It says that nothing has changed whenever it can.
        TestServer server([&](const Request& request, int, TestServer::Reply& r) {
          if (request.Has("if-none-match")) return r.Send(304);
          const std::string context = request.Header("x-featurehub");
          const json features =
              json::array({Feature("1", "who", ++version, "STRING", context)});
          if (way != kStreaming) {
            return r.Send(200, Body(features), "ETag: \"orm\"\r\n");
          }
          r.Stream();
          r.Event("features", features.dump(), "orm");
          r.Hang();
        });
        FakeSource source;
        std::vector<std::string> told;
        std::vector<std::thread> answers;
        source.on_start = source.on_context = [&](FakeSource& s) {
          const SourceContext context = s.repository->CurrentContext();
          told.push_back(context.header);
          answers.emplace_back([&version, r = s.repository, context] {
            std::this_thread::sleep_for(50ms);
            r->NotifyFeatures(
                json::array(
                    {Feature("1", "who", ++version, "STRING", context.header)}),
                FeatureSource::kFeatureHub, context.generation);
          });
        };
        ProviderOptions options =
            way == kOwn         ? FakeOptions(source)
            : way == kStreaming ? OptionsFor(server, kServerKey)
                                : PollingOptions(
                                      server, 200ms, kServerKey,
                                      way == kPassive
                                          ? ConnectMode::kPassivePolling
                                          : ConnectMode::kActivePolling);
        if (way == kActive) options.poll_interval = 60s;
        options.send_context = true;
        options.wait_for_ready = 3s;
        const TransportFactory own = options.transport_factory;
        std::shared_ptr<FeatureRepository> repository;
        FeatureHubProvider* provider = nullptr;
        int stale = 0;
        options.transport_factory =
            [&](const TransportTarget& target) -> std::unique_ptr<Transport> {
          repository = target.repository;
          repository->AddReadinessListener([&](Readiness readiness) {
            if (readiness != Readiness::kStale || stale++ > 0) return;
            const auto change = [&] {
              if (back == kRead) {
                EXPECT_EQ(Read(*provider, "who", Eating("tofu")),
                          SnackHeader("tofu"));
              } else {
                EXPECT_TRUE(provider->SetContext(Eating("tofu")).ok());
              }
            };
            back == kSetOnAnotherThread ? std::thread(change).join() : change();
          });
          if (own) return own(target);
          if (way == kStreaming) {
            return std::make_unique<internal::StreamingTransport>(target);
          }
          return std::make_unique<internal::PollingTransport>(target);
        };
        const auto owner = Make(options);
        provider = owner.get();
        ASSERT_TRUE(owner->Init(Eating("tofu")).ok());
        std::this_thread::sleep_for(250ms);  // the passive interval has passed
        const auto start = std::chrono::steady_clock::now();
        if (by_reading) {
          const std::string value = Read(*owner, "who", Eating("char-siu"));
          EXPECT_TRUE(value == "always wonder" ||
                      value == SnackHeader("char-siu"))
              << value;
        } else {
          EXPECT_TRUE(owner->SetContext(Eating("char-siu")).ok());
        }
        EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
        EXPECT_EQ(stale, 1);
        EXPECT_TRUE(Eventually(
            [&] { return repository->readiness() == Readiness::kReady; }));
        EXPECT_EQ(Read(*owner, "who", Eating("tofu")), SnackHeader("tofu"));
        if (way != kOwn) {
          for (const Request& request : server.requests()) {
            told.push_back(request.Header("x-featurehub"));
          }
        }
        EXPECT_EQ(told.back(), SnackHeader("tofu"));
        EXPECT_GE(std::count(told.begin(), told.end(), SnackHeader("tofu")), 2);
        EXPECT_LE(
            std::count(told.begin(), told.end(), SnackHeader("char-siu")), 1);
        for (std::thread& answer : answers) answer.join();
        ASSERT_TRUE(owner->Shutdown().ok());
      }
    }
  }
}

// A store's features are for every context.
TEST(Provider, AStoreAnswersAContextChange) {
  FakeSource source;
  source.on_start = [](FakeSource& s) {
    s.repository->NotifyFeatures(
        json::array({Feature("1", "kwong", 1, "STRING", "first")}));
  };
  source.on_context = [](FakeSource& s) {
    s.repository->NotifyFeatures(
        json::array({Feature("1", "kwong", 2, "STRING", "stored")}),
        FeatureSource::kStore);
  };
  ProviderOptions options = FakeOptions(source);
  options.send_context = true;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(Eating("char-siu")).ok());
  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(Read(*provider, "kwong", Eating("mango")), "stored");
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
}

TEST(Provider, ConnectionEventListeners) {
  FakeSource source;
  source.on_start = [](FakeSource& s) {
    s.repository->NotifyFeatures(json::array());
    s.repository->MarkEnvironmentStale();
  };
  const auto provider = Make(FakeOptions(source));
  std::vector<ConnectionEvent> early, late;
  provider->AddConnectionEventListener([&](auto e) { early.push_back(e); });
  EventLog log(*provider);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  provider->AddConnectionEventListener([&](auto e) { late.push_back(e); });
  EXPECT_THAT(early, ElementsAre(ConnectionEvent::kEnvironmentStale));
  EXPECT_THAT(late, ElementsAre(ConnectionEvent::kEnvironmentStale));
  EXPECT_THAT(log.AtLeast(2), ElementsAre("READY", "STALE"));
}

}  // namespace
}  // namespace featurehub::testing
