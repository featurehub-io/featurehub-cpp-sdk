#include "src/shared_store.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <set>

#include "src/js.h"
#include "src/repository_impl.h"
#include "test/provider_util.h"

// The stores' rules (feature-store.yaml), against a server the test controls.
namespace featurehub::internal {
namespace {

using namespace std::chrono_literals;
using ::testing::HasSubstr;
using featurehub::testing::Eventually;
using featurehub::testing::Feature;
using nlohmann::json;

// Features as "id:version". The key is the id.
json F(const std::string& text) {
  const size_t colon = text.find(':');
  const std::string id = text.substr(0, colon);
  return Feature(id, id, std::stoi(text.substr(colon + 1)), "STRING", text);
}
json Fs(const std::vector<std::string>& texts) {
  json features = json::array();
  for (const std::string& text : texts) features.push_back(F(text));
  return features;
}

struct FakeServer {
  std::mutex mutex;
  std::optional<std::string> item;
  int token = 0;
  bool down = false;
  bool too_large = false;
  bool writes_fail = false;
  int reads = 0;
  int write_attempts = 0;
  int writes = 0;
  std::function<void()> before_write;  // called without the lock
  std::function<void()> after_read;

  void Set(const std::vector<std::string>& features) {
    SetText(Fs(features).dump());
  }
  void SetText(std::optional<std::string> text) {
    const std::lock_guard<std::mutex> lock(mutex);
    item = std::move(text);
    ++token;
  }
  void SetWritesFail(bool fail) {
    const std::lock_guard<std::mutex> lock(mutex);
    writes_fail = fail;
  }
  void SetDown(bool is_down) {
    const std::lock_guard<std::mutex> lock(mutex);
    down = is_down;
  }
  template <typename T>
  T Get(T FakeServer::*member) {
    const std::lock_guard<std::mutex> lock(mutex);
    return this->*member;
  }
  // What it holds, as "id:version"; {"none"} if there is no item.
  std::set<std::string> Held() {
    const std::lock_guard<std::mutex> lock(mutex);
    if (!item) return {"none"};
    std::set<std::string> held;
    for (const json& f : json::parse(*item)) {
      held.insert(f["id"].get<std::string>() + ":" + f["version"].dump());
    }
    return held;
  }
};

class FakeBackend : public SharedBackend {
 public:
  explicit FakeBackend(FakeServer* server) : server_(server) {}
  absl::StatusOr<Stored> Read(const std::optional<std::string>& last) override {
    auto stored = BeginWrite();
    if (stored.ok() && stored->features && stored->sha == last) {
      return Stored{true, std::nullopt, stored->sha};
    }
    return stored;
  }
  absl::StatusOr<Stored> BeginWrite() override {
    Stored stored;
    {
      const std::lock_guard<std::mutex> lock(server_->mutex);
      ++server_->reads;
      if (server_->down) return absl::UnavailableError("down");
      token_ = server_->token;
      if (server_->item) stored.features = ParseStored(*server_->item);
      if (stored.features) stored.sha = FeaturesSha(*stored.features);
    }
    if (server_->after_read) server_->after_read();
    return stored;
  }
  absl::StatusOr<Written> Write(const std::string& features,
                                const std::string& /*sha*/) override {
    if (server_->before_write) server_->before_write();
    const std::lock_guard<std::mutex> lock(server_->mutex);
    ++server_->write_attempts;
    if (server_->down || server_->writes_fail) {
      return absl::UnavailableError("down");
    }
    if (server_->too_large) return Written::kTooLarge;
    if (server_->token != token_) return Written::kConflict;
    server_->item = features;
    ++server_->token;
    ++server_->writes;
    return Written::kYes;
  }
  bool used_old_connection() const override { return false; }

 private:
  FakeServer* server_;
  int token_ = 0;
};

class SharedStoreTest : public ::testing::Test {
 protected:
  // One process: a repository, and a store that follows it.
  struct Process {
    explicit Process(FakeServer* server, bool read_only = false,
                     std::optional<std::chrono::milliseconds> interval = 20ms,
                     bool attach = true, int attempts = 3)
        : store({"fake", "featurehub", 1ms, attempts, interval},
                [server](const std::string&) {
                  return std::make_unique<FakeBackend>(server);
                }) {
      target.repository = repository;
      target.api_key = "default/isaan/ling*orm";
      target.environment_id = "isaan";
      target.client_evaluated = true;
      target.read_only = read_only;
      target.log = [this](LogLevel, std::string_view message) {
        const std::lock_guard<std::mutex> lock(mutex);
        log += message;
      };
      repository->AddFeaturesChangedListener([this](const auto&) { ++changes; });
      if (attach) EXPECT_TRUE(store.Attach(target).ok());
    }
    // As a provider does when it is shut down: the listeners use this.
    ~Process() {
      store.Close();
      repository->impl().WaitForListeners(
          std::chrono::steady_clock::now() + 1s);
    }
    std::set<std::string> Held() {
      std::set<std::string> held;
      for (const auto& [id, version] : repository->impl().IdsAndVersions()) {
        held.insert(id + ":" + std::to_string(version));
      }
      return held;
    }
    // How many updates could not be written.
    size_t GivenUp() {
      const std::string text = Log();
      size_t count = 0;
      for (size_t at = 0; (at = text.find("gave up", at)) != std::string::npos;
           ++at) {
        ++count;
      }
      return count;
    }
    std::string Log() {
      const std::lock_guard<std::mutex> lock(mutex);
      return log;
    }
    std::mutex mutex;
    std::string log;
    std::atomic<int> changes{0};
    std::shared_ptr<FeatureRepository> repository =
        std::make_shared<FeatureRepository>();
    FeatureStoreTarget target;
    SharedStore store;
  };

  // Waits for a refresh that started after this was called to finish.
  void Settle() {
    const int reads = server_.Get(&FakeServer::reads);
    ASSERT_TRUE(Eventually(
        [&] { return server_.Get(&FakeServer::reads) >= reads + 3; }));
  }

  FakeServer server_;
};

using Set = std::set<std::string>;

TEST(FeaturesSha, Vectors) {
  EXPECT_EQ(FeaturesSha(std::vector<json>{}),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(FeaturesSha(std::vector<json>{{{"id", "only"}, {"version", 0}}}),
            "03a55f20ac287349c236160cf813e321e0084e7c2cdef7cabf43374a85a971a8");
  EXPECT_EQ(
      ShaOfVersions({{"f3c1a2b4-1d2e-4c5b-9a8b-7c6d5e4f3a2b", 3},
                   {"0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d", 12},
                   {"a0000000-0000-4000-8000-000000000000", 1}}),
      "ffef4b48076b58be67b0abe8baa76b13915242208613701a2d3a8328e3eb4ef1");
}

// memcache_store.write_vectors. Before each, the store has read `last`.
TEST_F(SharedStoreTest, WriteVectors) {
  struct Case {
    std::string name;
    char update;  // Set, Feature or Delete
    std::vector<std::string> incoming;
    std::optional<std::vector<std::string>> last;
    // With what could not be written, if it is not the same as last.
    std::optional<std::vector<std::string>> known;
    std::optional<std::vector<std::string>> stored;
    std::optional<Set> writes;
  };
  for (const Case& c : std::vector<Case>{
           {"first-set", 'S', {"ling:1", "orm:1"}, {}, {}, {},
            Set{"ling:1", "orm:1"}},
           {"unchanged-in-another-order", 'S', {"orm:1", "ling:1"},
            {{"ling:1", "orm:1"}}, {}, {{"ling:1", "orm:1"}}, {}},
           {"set-removes", 'S', {"ling:1"}, {{"ling:1", "orm:1"}}, {},
            {{"ling:1", "orm:1"}}, Set{"ling:1"}},
           {"set-keeps-anothers-addition", 'S', {"ling:2"}, {{"ling:1"}}, {},
            {{"ling:1", "tofu:1"}}, Set{"ling:2", "tofu:1"}},
           {"set-keeps-higher-versions", 'S', {"ling:1", "orm:2"},
            {{"ling:5", "orm:1"}}, {}, {{"ling:5", "orm:1"}},
            Set{"ling:5", "orm:2"}},
           {"set-removes-one-not-written", 'S', {"ling:1"}, {{"ling:1"}},
            {{"ling:1", "orm:1"}}, {{"ling:1", "orm:1"}}, Set{"ling:1"}},
           {"set-keeps-one-made-again", 'S', {"ling:1"}, {{"ling:1"}},
            {{"ling:1", "orm:1"}}, {{"ling:1", "orm:2"}}, {}},
           {"older-set-after-a-lost-write", 'S', {"ling:1"}, {{"ling:1"}},
            {{"ling:5"}}, {{"ling:1"}}, Set{"ling:5"}},
           {"older-set-after-eviction", 'S', {"ling:1"}, {{"ling:5"}}, {}, {},
            Set{"ling:5"}},
           {"empty-set", 'S', {}, {{"ling:1"}}, {}, {{"ling:1"}}, Set{}},
           {"feature-after-anothers-write", 'F', {"tofu:1"}, {{"ling:1"}}, {},
            {{"ling:2"}}, Set{"ling:2", "tofu:1"}},
           {"older-feature", 'F', {"ling:1"}, {{"ling:2"}}, {}, {{"ling:2"}},
            {}},
           {"feature-after-eviction", 'F', {"ling:2"}, {{"ling:1", "orm:1"}},
            {}, {}, Set{"ling:2", "orm:1"}},
           {"feature-without-a-full-set", 'F', {"ling:1"}, {}, {}, {}, {}},
           {"delete-after-anothers-write", 'D', {"ling:1"},
            {{"ling:1", "orm:1"}}, {}, {{"ling:1", "orm:1", "tofu:1"}},
            Set{"orm:1", "tofu:1"}},
           {"delete-after-eviction", 'D', {"ling:1"}, {{"ling:1", "orm:1"}}, {},
            {}, Set{"orm:1"}},
           {"delete-unknown", 'D', {"tofu:1"}, {{"ling:1"}}, {}, {{"ling:1"}},
            {}},
       }) {
    SCOPED_TRACE(c.name);
    FakeServer server;
    if (c.last) server.Set(*c.last);
    Process process(&server, false, 60s);
    if (c.known) {
      // Updates that could not be written.
      server.SetDown(true);
      size_t updates = 0;
      for (const std::string& feature : *c.known) {
        if (c.last && std::count(c.last->begin(), c.last->end(), feature) > 0) {
          continue;
        }
        process.repository->NotifyFeature(F(feature));
        ++updates;
        ASSERT_TRUE(Eventually([&] { return process.GivenUp() == updates; }));
      }
      server.SetDown(false);
    }
    server.SetText(c.stored ? std::optional(Fs(*c.stored).dump()) : std::nullopt);
    const int reads = server.Get(&FakeServer::reads);
    if (c.update == 'S') process.repository->NotifyFeatures(Fs(c.incoming));
    if (c.update == 'F') process.repository->NotifyFeature(F(c.incoming[0]));
    if (c.update == 'D') {
      process.repository->NotifyDeleteFeature(F(c.incoming[0]));
    }
    ASSERT_TRUE(Eventually([&] {
      return c.writes ? server.Get(&FakeServer::writes) == 1
                      : server.Get(&FakeServer::reads) > reads;
    }));
    process.store.Close();
    EXPECT_EQ(server.Get(&FakeServer::writes), c.writes ? 1 : 0);
    if (c.writes) EXPECT_EQ(server.Held(), *c.writes);
  }
}

TEST_F(SharedStoreTest, StoredFeaturesFirstAndNotWrittenBack) {
  server_.Set({"ling:1", "orm:1"});
  Process process(&server_);
  EXPECT_EQ(process.repository->readiness(), Readiness::kReady);
  EXPECT_EQ(process.Held(), (Set{"ling:1", "orm:1"}));
  EXPECT_TRUE(process.store.connected());
  // Another store's are not shared.
  process.repository->NotifyFeatures(Fs({"juad:1"}), FeatureSource::kStore);
  Settle();
  EXPECT_EQ(server_.Get(&FakeServer::write_attempts), 0);
}

TEST_F(SharedStoreTest, KeepsPropertiesItDoesNotKnow) {
  json feature = F("ling:1");
  feature["shop"] = {{"name", "omu&co"}, {"empty", json::object()}};
  server_.SetText(json::array({feature}).dump());
  Process process(&server_);
  process.repository->NotifyFeature(F("orm:1"));
  ASSERT_TRUE(Eventually([&] { return server_.Get(&FakeServer::writes) == 1; }));
  EXPECT_EQ(json::parse(*server_.Get(&FakeServer::item))[0], feature);
}

TEST_F(SharedStoreTest, ARefreshLoadsWhatOthersWrite) {
  server_.Set({"ling:1"});
  Process process(&server_);
  server_.Set({"ling:2", "orm:1"});
  ASSERT_TRUE(Eventually([&] { return process.Held() == Set{"ling:2", "orm:1"}; }));
  Settle();
  EXPECT_TRUE(Eventually([&] { return process.changes > 0; }));
  EXPECT_EQ(process.changes, 1);  // told once
}

// A write that merges in another process's feature, which the repository has
// not been given.
TEST_F(SharedStoreTest, Undelivered) {
  server_.Set({"ling:1"});
  Process process(&server_, false, 200ms);
  server_.Set({"ling:3", "tofu:1"});
  process.repository->NotifyFeatures(Fs({"ling:2"}));
  EXPECT_TRUE(Eventually([&] { return process.Held() == Set{"ling:3", "tofu:1"}; }));
  EXPECT_EQ(server_.Held(), (Set{"ling:3", "tofu:1"}));
}

TEST_F(SharedStoreTest, AFullSetWhileAttachingIsKeptAndWritten) {
  server_.Set({"ling:1", "gone:1"});
  std::atomic<bool> sent{false};
  Process process(&server_, false, 20ms, false);
  server_.after_read = [&] {
    if (!sent.exchange(true)) {
      process.repository->NotifyFeatures(Fs({"ling:2", "orm:1"}));
    }
  };
  ASSERT_TRUE(process.store.Attach(process.target).ok());
  ASSERT_TRUE(Eventually([&] { return server_.Held() == Set{"ling:2", "orm:1"}; }));
  Settle();
  EXPECT_EQ(process.Held(), (Set{"ling:2", "orm:1"}));
  EXPECT_EQ(process.changes, 0);
}

TEST_F(SharedStoreTest, ASingleUpdateWhileAttaching) {
  server_.Set({"ling:1", "orm:1"});
  std::atomic<bool> sent{false};
  Process process(&server_, false, 60s, false);
  server_.after_read = [&] {
    if (!sent.exchange(true)) process.repository->NotifyFeature(F("ling:2"));
  };
  ASSERT_TRUE(process.store.Attach(process.target).ok());
  // Without waiting for the refresh interval.
  EXPECT_TRUE(Eventually([&] { return process.Held() == Set{"ling:2", "orm:1"}; }));
  EXPECT_EQ(process.repository->readiness(), Readiness::kReady);
  EXPECT_EQ(server_.Held(), (Set{"ling:2", "orm:1"}));
}

TEST_F(SharedStoreTest, OutOfReachAtTheStart) {
  server_.Set({"ling:1", "gone:1"});
  server_.SetDown(true);
  Process process(&server_);
  EXPECT_FALSE(process.store.connected());
  EXPECT_THAT(process.Log(), HasSubstr("down"));
  process.repository->NotifyFeatures(Fs({"ling:2", "orm:1", "uni:1"}));
  process.repository->NotifyFeature(F("orm:2"));
  process.repository->NotifyDeleteFeature(F("uni:1"));
  Settle();
  EXPECT_EQ(process.Held(), (Set{"ling:2", "orm:2"}));
  server_.SetDown(false);
  // At the first read that succeeds, without another update.
  EXPECT_TRUE(Eventually([&] { return server_.Held() == Set{"ling:2", "orm:2"}; }));
  Settle();
  EXPECT_EQ(process.Held(), (Set{"ling:2", "orm:2"}));
}

TEST_F(SharedStoreTest, OutOfReachWithOnlySingleUpdates) {
  server_.Set({"ling:1", "orm:1"});
  server_.SetDown(true);
  Process process(&server_);
  process.repository->NotifyFeature(F("ling:2"));
  Settle();
  server_.SetDown(false);
  EXPECT_TRUE(Eventually([&] {
    return server_.Held() == Set{"ling:2", "orm:1"} &&
           process.Held() == Set{"ling:2", "orm:1"};
  }));
}

TEST_F(SharedStoreTest, ARefreshNeverWritesWhatWasLost) {
  Process process(&server_);
  process.repository->NotifyFeatures(Fs({"ling:1"}));
  ASSERT_TRUE(Eventually([&] { return server_.Held() == Set{"ling:1"}; }));
  server_.SetText(std::nullopt);
  Settle();
  EXPECT_EQ(server_.Held(), Set{"none"});
  EXPECT_EQ(process.Held(), Set{"ling:1"});
  process.repository->NotifyFeature(F("orm:1"));
  EXPECT_TRUE(Eventually([&] { return server_.Held() == Set{"ling:1", "orm:1"}; }));
}

TEST_F(SharedStoreTest, AWriteThatWasGivenUpIsNotUndone) {
  server_.Set({"ling:1", "orm:1"});
  Process process(&server_);
  server_.before_write = [this] {
    server_.SetText(server_.Get(&FakeServer::item));  // always another writer
  };
  process.repository->NotifyFeature(F("ling:2"));
  ASSERT_TRUE(Eventually(
      [&] { return process.Log().find("gave up") != std::string::npos; }));
  EXPECT_EQ(server_.Get(&FakeServer::write_attempts), 3);
  server_.Set({"ling:1", "orm:2"});
  ASSERT_TRUE(Eventually([&] { return process.Held() == Set{"ling:2", "orm:2"}; }));
  Settle();
  EXPECT_EQ(process.Held(), (Set{"ling:2", "orm:2"}));
  EXPECT_EQ(server_.Held(), (Set{"ling:1", "orm:2"}));  // a refresh only reads
}

TEST_F(SharedStoreTest, ARemovalThatWasGivenUp) {
  for (const bool full_set : {false, true}) {
    SCOPED_TRACE(full_set);
    FakeServer server;
    server.Set({"ling:1", "orm:1"});
    Process process(&server);
    std::atomic<bool> blocked{true};
    server.before_write = [&] {
      if (blocked) server.SetText(server.Get(&FakeServer::item));
    };
    const auto give_up = [&](auto update) {
      const int attempts = server.Get(&FakeServer::write_attempts);
      update();
      ASSERT_TRUE(Eventually([&] {
        return server.Get(&FakeServer::write_attempts) == attempts + 3;
      }));
    };
    // Version 3 never reached the server either.
    give_up([&] { process.repository->NotifyFeature(F("ling:3")); });
    give_up([&] {
      if (full_set) {
        process.repository->NotifyFeatures(Fs({"orm:1"}));
      } else {
        process.repository->NotifyDeleteFeature(F("ling:3"));
      }
    });
    server.Set({"ling:3", "orm:2"});
    ASSERT_TRUE(Eventually([&] { return process.Held() == Set{"orm:2"}; }));
    EXPECT_EQ(server.Held(), (Set{"ling:3", "orm:2"}));
    // The next write removes it.
    blocked = false;
    process.repository->NotifyFeature(F("tofu:1"));
    EXPECT_TRUE(Eventually([&] { return server.Held() == Set{"orm:2", "tofu:1"}; }));
    EXPECT_EQ(process.Held(), (Set{"orm:2", "tofu:1"}));
  }
}

TEST_F(SharedStoreTest, AGivenUpRemovalKeepsWhatWasMadeAgain) {
  server_.Set({"ling:1", "orm:1"});
  Process process(&server_);
  std::atomic<bool> blocked{true};
  server_.before_write = [&] {
    if (blocked) server_.SetText(server_.Get(&FakeServer::item));
  };
  process.repository->NotifyDeleteFeature(F("ling:1"));
  ASSERT_TRUE(Eventually(
      [&] { return server_.Get(&FakeServer::write_attempts) == 3; }));
  server_.Set({"ling:2", "orm:1"});  // another process stored a newer one
  EXPECT_TRUE(Eventually([&] { return process.Held() == Set{"ling:2", "orm:1"}; }));
}

TEST_F(SharedStoreTest, ADeletionLeavesAFeatureMadeAgainWithTheKey) {
  json again = F("new:1");
  again["key"] = "ling";
  server_.SetText(json::array({again, F("orm:1")}).dump());
  Process process(&server_);
  process.repository->NotifyDeleteFeature({{"id", "ling"}, {"key", "ling"}});
  Settle();
  EXPECT_EQ(server_.Held(), (Set{"new:1", "orm:1"}));
  process.repository->NotifyDeleteFeature({{"key", "ling"}});
  EXPECT_TRUE(Eventually([&] { return server_.Held() == Set{"orm:1"}; }));
}

TEST_F(SharedStoreTest, TooLargeIsTriedOnce) {
  Process process(&server_);
  server_.too_large = true;
  process.repository->NotifyFeatures(Fs({"ling:1"}));
  ASSERT_TRUE(Eventually(
      [&] { return process.Log().find("too large") != std::string::npos; }));
  EXPECT_EQ(server_.Get(&FakeServer::write_attempts), 1);
}

TEST_F(SharedStoreTest, UnreadableIsIgnoredThenReplaced) {
  for (const char* const text : {"null", "{", "{}", "[1]", "\"ling\""}) {
    FakeServer server;
    server.SetText(text);
    Process process(&server);
    EXPECT_EQ(process.repository->readiness(), Readiness::kNotReady) << text;
    process.repository->NotifyFeatures(Fs({"ling:1"}));
    EXPECT_TRUE(Eventually([&] {
      return server.Get(&FakeServer::writes) == 1;
    })) << text;
    EXPECT_EQ(server.Held(), Set{"ling:1"});
  }
}

// Conformance store-nothing-valid.
TEST_F(SharedStoreTest, ASetWithNothingValidIsNotAnEmptyOne) {
  for (const bool read_only : {false, true}) {
    for (const char* const text : {"[{}]", "[null]"}) {
      SCOPED_TRACE(text + std::string(read_only ? ", read-only" : ""));
      server_.Set({"ling:1"});
      Process process(&server_, read_only);
      server_.SetText(text);
      Settle();
      EXPECT_EQ(process.Held(), Set{"ling:1"});
      EXPECT_EQ(process.changes, 0);
      // What is not valid is skipped when something is.
      server_.SetText("[null, {}, " + F("ling:2").dump() + "]");
      EXPECT_TRUE(Eventually([&] { return process.Held() == Set{"ling:2"}; }));
      server_.SetText("[]");
      EXPECT_TRUE(Eventually([&] { return process.Held() == Set{}; }));
    }
  }
}

// Conformance redis-refresh-keeps-renames.
TEST_F(SharedStoreTest, ARefreshKeepsRenames) {
  const auto named = [](const std::string& key, const std::string& type) {
    return Feature("1", key, 1, type, "pastry");
  };
  for (const auto& [full_set, set_before] :
       {std::pair(true, true), std::pair(false, true), std::pair(false, false)}) {
    SCOPED_TRACE(full_set ? "full set" : "single feature");
    SCOPED_TRACE(set_before);
    server_.SetText(json::array({named("kwong", "STRING")}).dump());
    Process process(&server_);
    const auto value = [&process](const char* key) {
      return process.repository->impl().Evaluate(key, {}, {}).value;
    };
    if (set_before) {
      process.repository->NotifyFeatures(
          json::array({named("kwong", "STRING")}));
    }
    // The store is not written, as no version is new.
    const json renamed = named("kwong-pastry", "STRING");
    if (full_set) {
      process.repository->NotifyFeatures(json::array({renamed}));
    } else {
      process.repository->NotifyFeature(renamed);
    }
    Settle();
    // Another process adds a feature.
    server_.SetText(json::array({named("kwong", "STRING"), F("orm:2")}).dump());
    ASSERT_TRUE(
        Eventually([&] { return process.Held() == Set{"1:1", "orm:2"}; }));
    EXPECT_EQ(value("kwong-pastry"), "pastry");
    EXPECT_TRUE(value("kwong").is_null());
    // The old key is not written when the store has lost its features either.
    Settle();
    server_.SetText(std::nullopt);
    process.repository->NotifyFeature(F("orm:3"));
    ASSERT_TRUE(
        Eventually([&] { return server_.Held() == Set{"1:1", "orm:3"}; }));
    const std::lock_guard<std::mutex> lock(server_.mutex);
    EXPECT_THAT(*server_.item, HasSubstr("kwong-pastry"));
    EXPECT_THAT(*server_.item, ::testing::Not(HasSubstr("\"kwong\"")));
  }
}

// The same for a lock, type or strategy: what FeatureHub sent last is kept,
// unless a stored copy, or one this process has, is strictly newer.
TEST_F(SharedStoreTest, KeepsWhatFeatureHubSentAtTheSameVersion) {
  json locked = F("ling:1");
  locked["l"] = true;
  json number = F("ling:1");
  number["type"] = "NUMBER";
  number["value"] = 28;
  json value = F("ling:1");
  value["value"] = "char-siu";
  json strategies = F("ling:1");
  strategies["strategies"] = {
      {{"id", "isaan"}, {"percentage", 1000000}, {"value", "pastry"}}};
  for (const json& changed : {locked, number, value, strategies}) {
    for (const bool full_set : {true, false}) {
      SCOPED_TRACE(changed.dump());
      SCOPED_TRACE(full_set ? "full set" : "single feature");
      FakeServer server;
      server.Set({"ling:1"});
      Process process(&server);
      const auto expect_changed = [&] {
        const auto held =
            process.repository->impl().Evaluate("ling", {}, {});
        ASSERT_NE(held.feature, nullptr);
        EXPECT_EQ(held.feature->value, changed["value"]);
        EXPECT_EQ(held.feature->locked, changed.value("l", false));
        EXPECT_EQ(held.feature->type == FeatureType::kNumber,
                  changed["type"] == "NUMBER");
        EXPECT_EQ(held.feature->strategies.size(),
                  changed.contains("strategies") ? 1u : 0u);
      };
      process.repository->NotifyFeatures(Fs({"ling:1"}));
      if (full_set) {
        process.repository->NotifyFeatures(json::array({changed}));
      } else {
        process.repository->NotifyFeature(changed);
      }
      expect_changed();
      std::this_thread::sleep_for(50ms);
      // Another process adds a feature, and a refresh loads it.
      server.Set({"ling:1", "orm:1"});
      ASSERT_TRUE(
          Eventually([&] { return process.Held() == Set{"ling:1", "orm:1"}; }));
      expect_changed();
      // It is what is written if the store loses its features.
      std::this_thread::sleep_for(50ms);
      server.SetText(std::nullopt);
      process.repository->NotifyFeature(F("orm:2"));
      ASSERT_TRUE(
          Eventually([&] { return server.Held() == Set{"ling:1", "orm:2"}; }));
      {
        const std::lock_guard<std::mutex> lock(server.mutex);
        const json written = json::parse(*server.item);
        EXPECT_EQ(std::count(written.begin(), written.end(), changed), 1)
            << written;
      }
      // One that is newer is used.
      server.Set({"ling:2", "orm:2"});
      ASSERT_TRUE(
          Eventually([&] { return process.Held() == Set{"ling:2", "orm:2"}; }));
    }
  }
}

// Conformance redis-emptied-after-merge.
TEST_F(SharedStoreTest, WhatAnotherProcessRemovedIsNotWrittenAgain) {
  Process process(&server_, false, 300ms);
  process.repository->NotifyFeatures(Fs({"ling:1", "orm:1"}));
  ASSERT_TRUE(
      Eventually([&] { return server_.Held() == Set{"ling:1", "orm:1"}; }));
  // It removes ling and adds tofu, and this one writes before it looks.
  server_.Set({"orm:1", "tofu:1"});
  process.repository->NotifyFeature(F("orm:2"));
  ASSERT_TRUE(
      Eventually([&] { return server_.Held() == Set{"orm:2", "tofu:1"}; }));
  server_.SetText(std::nullopt);
  process.repository->NotifyFeature(F("orm:3"));
  EXPECT_TRUE(
      Eventually([&] { return server_.Held() == Set{"orm:3", "tofu:1"}; }));
  EXPECT_TRUE(
      Eventually([&] { return process.Held() == Set{"orm:3", "tofu:1"}; }));
}

// An update that could not be written is still this process's.
TEST_F(SharedStoreTest, AnUnwrittenUpdateIsWrittenIfTheStoreIsEmptied) {
  server_.Set({"ling:1"});
  Process process(&server_, false, 60s);
  server_.SetDown(true);
  process.repository->NotifyFeature(F("orm:1"));
  ASSERT_TRUE(Eventually([&] { return process.GivenUp() == 1; }));
  server_.SetDown(false);
  process.repository->NotifyFeature(F("ling:2"));
  ASSERT_TRUE(
      Eventually([&] { return server_.Get(&FakeServer::writes) == 1; }));
  server_.SetText(std::nullopt);
  process.repository->NotifyFeature(F("ling:3"));
  EXPECT_TRUE(
      Eventually([&] { return server_.Held() == Set{"ling:3", "orm:1"}; }));
}

// Conformance redis-removes-unwritten: a refresh does not bring it back.
TEST_F(SharedStoreTest, ASetRemovesWhatAnotherProcessStored) {
  server_.Set({"ling:1"});
  Process process(&server_);
  server_.SetDown(true);
  process.repository->NotifyFeature(F("orm:1"));
  ASSERT_TRUE(Eventually([&] { return process.GivenUp() == 1; }));
  process.repository->NotifyFeatures(Fs({"ling:1"}));
  ASSERT_TRUE(Eventually([&] { return process.GivenUp() == 2; }));
  server_.Set({"ling:1", "orm:1", "tofu:1"});
  server_.SetDown(false);
  EXPECT_TRUE(
      Eventually([&] { return process.Held() == Set{"ling:1", "tofu:1"}; }));
  Settle();
  EXPECT_EQ(process.Held(), (Set{"ling:1", "tofu:1"}));
}

// Even if the stored copy is newer than the one this process read.
TEST_F(SharedStoreTest, ASetRemovesANewerCopyOfWhatThisProcessRead) {
  server_.Set({"ling:1", "orm:1"});
  Process process(&server_, false, 60s);
  server_.Set({"ling:1", "orm:5", "tofu:1"});
  process.repository->NotifyFeatures(Fs({"ling:2"}));
  const Set expected{"ling:2", "tofu:1"};
  EXPECT_TRUE(Eventually([&] { return server_.Held() == expected; }));
  EXPECT_EQ(server_.Held(), expected);
}

// Conformance redis-older-set-keeps-newer.
TEST_F(SharedStoreTest, AnOlderSetKeepsWhatIsNewer) {
  for (const bool renamed : {false, true}) {
    for (const bool read_before : {false, true}) {
      SCOPED_TRACE(renamed);
      SCOPED_TRACE(read_before);
      FakeServer server;
      server.Set({"ling:1"});
      if (!read_before) server.SetDown(true);
      Process process(&server, false, 20ms);
      server.SetDown(true);
      process.repository->NotifyFeature(F("ling:5"));
      const json set = json::array(
          {Feature("ling", renamed ? "kwong" : "ling", 1, "STRING", "older")});
      process.repository->NotifyFeatures(set);
      std::this_thread::sleep_for(50ms);
      server.SetText(std::nullopt);
      server.SetDown(false);
      process.repository->NotifyFeature(F("orm:1"));
      const Set expected{renamed ? "ling:1" : "ling:5", "orm:1"};
      EXPECT_TRUE(Eventually([&] { return server.Held() == expected; }));
      EXPECT_EQ(process.Held(), expected);
    }
  }
}

// Conformance redis-first-set-after-singles and memcache-first-set-after-singles.
TEST_F(SharedStoreTest, TheFirstSetKeepsNewerSingleFeatures) {
  Process process(&server_, false, 60s);
  process.repository->NotifyFeature(F("ling:5"));
  process.repository->NotifyFeature(F("orm:1"));
  process.repository->NotifyFeature(F("uni:3"));
  process.repository->NotifyDeleteFeature(F("uni:3"));
  // One read to start with, and two for each: to write it, and then to load.
  ASSERT_TRUE(
      Eventually([&] { return server_.Get(&FakeServer::reads) == 9; }));
  EXPECT_EQ(server_.Get(&FakeServer::write_attempts), 0);
  // Another process has stored orm, which the set leaves out.
  server_.Set({"ling:1", "orm:1", "tofu:1"});
  process.repository->NotifyFeatures(Fs({"ling:1", "uni:1"}));
  const Set expected{"ling:5", "uni:1", "tofu:1"};
  EXPECT_TRUE(Eventually([&] { return server_.Held() == expected; }));
  EXPECT_EQ(process.Held(), (Set{"ling:5", "uni:1"}));
}

// Conformance store-first-write-given-up.
TEST_F(SharedStoreTest, AFirstWriteThatWasGivenUpIsTriedAgain) {
  for (const bool while_attaching : {false, true}) {
    SCOPED_TRACE(while_attaching);
    FakeServer server;
    server.Set({"ling:1", "gone:1"});
    server.SetWritesFail(true);
    Process process(&server, false, 20ms, false);
    std::atomic<bool> gone_seen{false};
    process.repository->AddFeaturesChangedListener([&](const auto& keys) {
      if (std::count(keys.begin(), keys.end(), "gone") > 0) gone_seen = true;
    });
    std::atomic<bool> sent{false};
    if (while_attaching) {
      server.after_read = [&] {
        if (!sent.exchange(true)) {
          process.repository->NotifyFeatures(Fs({"ling:2", "orm:1"}));
        }
      };
    } else {
      server.SetDown(true);
    }
    ASSERT_TRUE(process.store.Attach(process.target).ok());
    if (!while_attaching) {
      process.repository->NotifyFeatures(Fs({"ling:2", "orm:1"}));
      server.SetDown(false);
    }
    ASSERT_TRUE(Eventually([&] { return process.GivenUp() >= 3; }));
    EXPECT_EQ(server.Held(), (Set{"ling:1", "gone:1"}));
    EXPECT_EQ(process.Held(), (Set{"ling:2", "orm:1"}));
    // What FeatureHub sends meanwhile is part of it.
    process.repository->NotifyFeature(F("orm:2"));
    process.repository->NotifyFeature(F("uni:1"));
    process.repository->NotifyDeleteFeature(F("uni:1"));
    server.Set({"ling:1", "gone:1", "tofu:1"});
    const size_t given_up = process.GivenUp();
    ASSERT_TRUE(Eventually([&] { return process.GivenUp() >= given_up + 5; }));
    EXPECT_EQ(process.Held(), (Set{"ling:2", "orm:2"}));
    server.SetWritesFail(false);
    const Set expected{"ling:2", "orm:2", "tofu:1"};
    EXPECT_TRUE(Eventually([&] { return server.Held() == expected; }));
    EXPECT_TRUE(Eventually([&] { return process.Held() == expected; }));
    EXPECT_FALSE(gone_seen);

    // From then on a refresh only reads.
    const int writes = server.Get(&FakeServer::writes);
    server.SetText(std::nullopt);
    const int reads = server.Get(&FakeServer::reads);
    EXPECT_TRUE(
        Eventually([&] { return server.Get(&FakeServer::reads) >= reads + 3; }));
    EXPECT_EQ(server.Get(&FakeServer::writes), writes);
    EXPECT_EQ(server.Held(), Set{"none"});
  }
}

// Conformance store-never-filled. The store could be read, and was empty.
TEST_F(SharedStoreTest, AStoreThatWasNeverFilledIsWrittenAtARefresh) {
  for (const bool another_stores : {false, true}) {
    SCOPED_TRACE(another_stores);
    FakeServer server;
    server.SetWritesFail(true);
    Process process(&server);
    process.repository->NotifyFeature(F("ling:1"));
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(server.Get(&FakeServer::write_attempts), 0);

    process.repository->NotifyFeatures(Fs({"ling:1", "orm:1", "uni:1"}));
    ASSERT_TRUE(Eventually([&] { return process.GivenUp() >= 1; }));
    process.repository->NotifyFeature(F("orm:2"));
    process.repository->NotifyDeleteFeature(F("uni:1"));
    ASSERT_TRUE(Eventually([&] { return process.GivenUp() >= 6; }));
    EXPECT_EQ(server.Held(), Set{"none"});
    EXPECT_EQ(process.Held(), (Set{"ling:1", "orm:2"}));

    Set expected{"ling:1", "orm:2"};
    if (another_stores) {
      server.Set({"ling:3", "tofu:1"});
      expected = {"ling:3", "orm:2", "tofu:1"};
      ASSERT_TRUE(Eventually([&] { return process.Held() == expected; }));
      server.SetWritesFail(false);
      std::this_thread::sleep_for(100ms);
      EXPECT_EQ(server.Held(), (Set{"ling:3", "tofu:1"}));
    } else {
      server.SetWritesFail(false);
      EXPECT_TRUE(Eventually([&] { return server.Held() == expected; }));
    }
    EXPECT_EQ(process.Held(), expected);

    // From then on a refresh only reads.
    const int writes = server.Get(&FakeServer::writes);
    server.SetText(std::nullopt);
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(server.Get(&FakeServer::writes), writes);
    EXPECT_EQ(server.Held(), Set{"none"});
    EXPECT_EQ(process.Held(), expected);
  }
}

// A lock has no new version, but is still part of what was given up.
TEST_F(SharedStoreTest, AWriteOfALockThatWasGivenUp) {
  json locked = F("ling:1");
  locked["l"] = true;
  for (const bool first_read_fails : {false, true}) {
    SCOPED_TRACE(first_read_fails);
    FakeServer server;
    server.SetWritesFail(true);
    server.SetDown(first_read_fails);
    Process process(&server);
    process.repository->NotifyFeatures(Fs({"ling:1", "orm:1"}));
    if (first_read_fails) {
      std::this_thread::sleep_for(50ms);
      server.SetDown(false);
    }
    ASSERT_TRUE(Eventually([&] { return process.GivenUp() >= 1; }));
    process.repository->NotifyFeature(locked);
    const size_t given_up = process.GivenUp();
    ASSERT_TRUE(Eventually([&] { return process.GivenUp() >= given_up + 3; }));
    server.SetWritesFail(false);
    ASSERT_TRUE(Eventually(
        [&] { return server.Held() == Set{"ling:1", "orm:1"}; }));
    const std::lock_guard<std::mutex> lock(server.mutex);
    const json written = json::parse(*server.item);
    EXPECT_EQ(std::count(written.begin(), written.end(), locked), 1) << written;
  }
}

// Conformance redis-follows-first: an update with the full set's version, sent
// before the store can be read, replaces what the set had. An older one does not.
TEST_F(SharedStoreTest, AnUpdateAtTheSameVersionBeforeTheFirstRead) {
  server_.SetDown(true);
  Process process(&server_);
  json locked = F("ling:2");
  locked["l"] = true;
  process.repository->NotifyFeatures(Fs({"ling:2", "orm:1"}));
  process.repository->NotifyFeature(locked);
  process.repository->NotifyFeature(F("ling:1"));
  std::this_thread::sleep_for(100ms);  // for the store to be told
  server_.SetDown(false);
  const Set expected{"ling:2", "orm:1"};
  ASSERT_TRUE(Eventually([&] { return server_.Held() == expected; }));
  const std::lock_guard<std::mutex> lock(server_.mutex);
  const json written = json::parse(*server_.item);
  EXPECT_EQ(std::count(written.begin(), written.end(), locked), 1) << written;
}

// Another process stores its features between the refresh's read and its write.
TEST_F(SharedStoreTest, FillingAStoreKeepsWhatAnotherProcessStored) {
  server_.SetWritesFail(true);
  std::atomic<int> attempts{0};
  server_.before_write = [&] {
    if (++attempts == 4) {  // the first of the refresh's three
      server_.Set({"ling:3", "tofu:1"});
      server_.SetWritesFail(false);
    }
  };
  Process process(&server_);
  process.repository->NotifyFeatures(Fs({"ling:1", "orm:1"}));
  const Set expected{"ling:3", "orm:1", "tofu:1"};
  EXPECT_TRUE(Eventually([&] { return server_.Held() == expected; }));
  EXPECT_TRUE(Eventually([&] { return process.Held() == expected; }));
}

// The write read another process's features and then failed: they have been seen
// there, so once the store is emptied they may have been deleted. The next
// update writes them back as they were seen, but for what FeatureHub deleted.
TEST_F(SharedStoreTest, AStoreAWriteFoundFeaturesInIsNotFilled) {
  for (const std::string seen : {"features", "deleted since", "none"}) {
    SCOPED_TRACE(seen);
    FakeServer server;
    server.SetWritesFail(true);
    std::atomic<bool> stored{false};
    // Between the read and the write, for the next attempt to find.
    server.before_write = [&] {
      if (stored.exchange(true)) return;
      server.Set(seen == "none" ? std::vector<std::string>()
                                : std::vector<std::string>{"ling:3", "tofu:1"});
    };
    // Too long an interval for a refresh to find them first.
    Process process(&server, false, 400ms, true, 2);
    process.repository->NotifyFeatures(Fs({"ling:1", "orm:1"}));
    ASSERT_TRUE(Eventually([&] { return process.GivenUp() == 1; }));
    if (seen == "deleted since") {
      process.repository->NotifyDeleteFeature(F("tofu:1"));
      ASSERT_TRUE(Eventually([&] { return process.GivenUp() == 2; }));
    }
    server.SetText(std::nullopt);
    server.SetWritesFail(false);
    const int reads = server.Get(&FakeServer::reads);
    ASSERT_TRUE(Eventually(
        [&] { return server.Get(&FakeServer::reads) >= reads + 2; }));
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(server.Get(&FakeServer::writes), 0);
    EXPECT_EQ(server.Held(), Set{"none"});
    process.repository->NotifyFeature(F("orm:2"));
    const Set expected = seen == "features" ? Set{"ling:3", "orm:2", "tofu:1"}
                         : seen == "none"   ? Set{"ling:1", "orm:2"}
                                            : Set{"ling:3", "orm:2"};
    EXPECT_TRUE(Eventually([&] { return server.Held() != Set{"none"}; }));
    EXPECT_EQ(server.Held(), expected);
    EXPECT_TRUE(Eventually([&] { return process.Held() == expected; }));
  }
}

// One that came while the store connected is written whatever was seen there.
TEST_F(SharedStoreTest, AFirstWriteIsTriedThoughTheStoreWasEmptiedSince) {
  Process process(&server_, false, 20ms, false);
  std::atomic<bool> sent{false};
  server_.after_read = [&] {
    if (!sent.exchange(true)) {
      process.repository->NotifyFeatures(Fs({"ling:1", "orm:1"}));
    }
  };
  server_.SetWritesFail(true);
  ASSERT_TRUE(process.store.Attach(process.target).ok());
  ASSERT_TRUE(Eventually([&] { return process.GivenUp() >= 1; }));
  server_.Set({"ling:1", "tofu:1"});
  const size_t given_up = process.GivenUp();
  ASSERT_TRUE(Eventually([&] { return process.GivenUp() >= given_up + 2; }));
  server_.SetText(std::nullopt);
  server_.SetWritesFail(false);
  const Set expected{"ling:1", "orm:1", "tofu:1"};
  EXPECT_TRUE(Eventually([&] { return server_.Held() == expected; }));
  EXPECT_TRUE(Eventually([&] { return process.Held() == expected; }));
}

// A rename that comes before the stored features are first loaded.
TEST_F(SharedStoreTest, TheFirstLoadKeepsRenames) {
  const auto named = [](const char* key) {
    return Feature("1", key, 1, "STRING", "pastry");
  };
  for (const bool out_of_reach : {false, true}) {
    SCOPED_TRACE(out_of_reach);
    FakeServer server;
    server.SetText(json::array({named("kwong"), F("orm:1")}).dump());
    server.SetDown(out_of_reach);
    Process process(&server, false, 20ms, false);
    std::atomic<bool> sent{false};
    if (!out_of_reach) {
      server.after_read = [&] {
        if (!sent.exchange(true)) {
          process.repository->NotifyFeature(named("kwong-pastry"));
        }
      };
    }
    ASSERT_TRUE(process.store.Attach(process.target).ok());
    if (out_of_reach) {
      process.repository->NotifyFeature(named("kwong-pastry"));
      server.SetDown(false);
    }
    const Set both{"1:1", "orm:1"};
    for (const bool refreshed : {false, true}) {
      SCOPED_TRACE(refreshed);
      ASSERT_TRUE(Eventually([&] {
        return process.Held() == (refreshed ? Set{"1:1", "orm:2"} : both);
      }));
      const FeatureRepository::Impl& repository = process.repository->impl();
      EXPECT_EQ(repository.Evaluate("kwong-pastry", {}, {}).value, "pastry");
      EXPECT_EQ(repository.Evaluate("kwong", {}, {}).feature, nullptr);
      server.SetText(json::array({named("kwong"), F("orm:2")}).dump());
    }
  }
}

// Conformance store-first-write-keeps-others.
TEST_F(SharedStoreTest, AFirstWriteKeepsWhatOthersStoredSince) {
  for (const bool between_attempts : {false, true}) {
    SCOPED_TRACE(between_attempts);
    FakeServer server;
    Process process(&server, false, 20ms, false);
    std::atomic<bool> sent{false};
    server.after_read = [&] {
      if (!sent.exchange(true)) {
        process.repository->NotifyFeatures(Fs({"ling:1", "orm:1"}));
      }
    };
    std::atomic<bool> stored{false};
    if (between_attempts) {
      server.before_write = [&] {
        if (!stored.exchange(true)) server.Set({"tofu:1"});
      };
    } else {
      server.SetWritesFail(true);
    }
    ASSERT_TRUE(process.store.Attach(process.target).ok());
    if (!between_attempts) {
      ASSERT_TRUE(Eventually([&] { return process.GivenUp() >= 1; }));
      server.Set({"ling:1", "orm:1", "tofu:1"});
      server.SetWritesFail(false);
    }
    const Set expected{"ling:1", "orm:1", "tofu:1"};
    EXPECT_TRUE(Eventually([&] { return process.Held() == expected; }));
    EXPECT_EQ(server.Held(), expected);
    EXPECT_EQ(process.GivenUp() > 0, !between_attempts);
  }
}

// One that is too large is not tried again until FeatureHub changes it.
TEST_F(SharedStoreTest, AStoreThatWasNeverFilledAndASetThatIsTooLarge) {
  server_.too_large = true;
  Process process(&server_);
  process.repository->NotifyFeatures(Fs({"ling:1"}));
  ASSERT_TRUE(Eventually([&] { return process.GivenUp() == 1; }));
  Settle();
  EXPECT_EQ(server_.Get(&FakeServer::write_attempts), 1);
}

// With no full set, the stored features are loaded though it is given up.
TEST_F(SharedStoreTest, AFirstWriteOfASingleFeatureDoesNotHoldUpLoading) {
  server_.Set({"ling:1", "tofu:1"});
  server_.SetWritesFail(true);
  server_.SetDown(true);
  Process process(&server_);
  process.repository->NotifyFeature(F("ling:2"));
  server_.SetDown(false);
  EXPECT_TRUE(
      Eventually([&] { return process.Held() == Set{"ling:2", "tofu:1"}; }));
  EXPECT_TRUE(Eventually([&] { return process.GivenUp() >= 1; }));
  EXPECT_EQ(process.Held(), (Set{"ling:2", "tofu:1"}));
  EXPECT_EQ(server_.Held(), (Set{"ling:1", "tofu:1"}));
}

TEST_F(SharedStoreTest, AFirstWriteThatIsTooLargeWaitsForAChange) {
  server_.Set({"ling:1", "gone:1"});
  server_.SetDown(true);
  Process process(&server_);
  process.repository->NotifyFeatures(Fs({"ling:2"}));
  server_.too_large = true;
  server_.SetDown(false);
  ASSERT_TRUE(Eventually([&] { return process.GivenUp() == 1; }));
  Settle();
  EXPECT_EQ(server_.Get(&FakeServer::write_attempts), 1);
  EXPECT_EQ(process.Held(), Set{"ling:2"});
  server_.too_large = false;
  process.repository->NotifyFeature(F("orm:1"));
  EXPECT_TRUE(
      Eventually([&] { return server_.Held() == Set{"ling:2", "orm:1"}; }));
}

TEST_F(SharedStoreTest, SeveralProcessesAtOnce) {
  server_.Set({});
  std::vector<std::unique_ptr<Process>> processes;
  for (int i = 0; i < 4; ++i) {
    // Enough attempts for none to be given up, however slow this is.
    processes.push_back(
        std::make_unique<Process>(&server_, false, 20ms, true, 100000));
  }
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&processes, i] {
      for (int version = 1; version <= 25; ++version) {
        processes[i]->repository->NotifyFeature(
            F("f" + std::to_string(i) + ":" + std::to_string(version)));
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  const Set all = {"f0:25", "f1:25", "f2:25", "f3:25"};
  EXPECT_TRUE(Eventually([&] { return server_.Held() == all; }));
  for (const auto& process : processes) {
    EXPECT_TRUE(Eventually([&] { return process->Held() == all; }));
  }
}

TEST_F(SharedStoreTest, ClosingStopsWritesAndWaits) {
  server_.Set({"ling:1"});
  auto store = std::make_unique<SharedStore>(
      SharedStoreOptions{"fake", "p", 60s, 10, 60s}, [this](const std::string&) {
        return std::make_unique<FakeBackend>(&server_);
      });
  Process process(&server_, false, 60s, false);
  ASSERT_TRUE(store->Attach(process.target).ok());
  EXPECT_FALSE(store->Attach(process.target).ok());  // already in use
  server_.SetDown(true);
  const int reads = server_.Get(&FakeServer::reads);
  process.repository->NotifyFeature(F("ling:2"));
  ASSERT_TRUE(Eventually([&] { return server_.Get(&FakeServer::reads) > reads; }));
  const auto start = std::chrono::steady_clock::now();
  store->Close();
  store->Close();
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
  server_.SetDown(false);
  process.repository->NotifyFeature(F("ling:3"));
  std::this_thread::sleep_for(30ms);
  EXPECT_EQ(server_.Held(), Set{"ling:1"});
  // It can be attached again, as a provider can be registered again.
  EXPECT_TRUE(store->Attach(process.target).ok());
}

TEST_F(SharedStoreTest, ClosingFromAListener) {
  server_.Set({"ling:1"});
  Process process(&server_);
  std::atomic<bool> closed{false};
  process.repository->AddFeaturesChangedListener([&](const auto&) {
    process.store.Close();
    closed = true;
  });
  server_.Set({"ling:2"});
  EXPECT_TRUE(Eventually([&] { return closed.load(); }));
  // The thread was left to finish.
  std::this_thread::sleep_for(50ms);
}

TEST_F(SharedStoreTest, Refuses) {
  Process process(&server_, false, 20ms, false);
  process.target.api_key = "";
  EXPECT_FALSE(process.store.Attach(process.target).ok());
  process.target.api_key = "default/isaan/lingorm";
  process.target.client_evaluated = false;
  EXPECT_FALSE(process.store.Attach(process.target).ok());
  for (const auto interval : {0ms, -1ms}) {
    EXPECT_FALSE(CheckSharedStoreOptions({"fake", "p", 1ms, 1, interval}).ok());
  }
}

TEST_F(SharedStoreTest, ReadOnlyFollowsTheStoreAndNeverWrites) {
  server_.Set({"ling:5", "orm:1"});
  Process process(&server_, true);
  EXPECT_EQ(process.Held(), (Set{"ling:5", "orm:1"}));
  // The only source, so it wins whatever the versions.
  server_.Set({"ling:3", "tofu:1"});
  EXPECT_TRUE(Eventually([&] { return process.Held() == Set{"ling:3", "tofu:1"}; }));
  EXPECT_TRUE(Eventually([&] { return process.changes > 0; }));
  EXPECT_EQ(process.changes, 1);

  // A failing, empty or unreadable store changes nothing.
  server_.SetDown(true);
  Settle();
  server_.SetDown(false);
  for (const std::optional<std::string> text :
       {std::optional<std::string>(), std::optional<std::string>("null")}) {
    server_.SetText(text);
    Settle();
    EXPECT_EQ(process.Held(), (Set{"ling:3", "tofu:1"}));
    EXPECT_EQ(process.repository->readiness(), Readiness::kReady);
  }
  process.repository->NotifyFeature(F("uni:1"));
  Settle();
  EXPECT_EQ(server_.Get(&FakeServer::write_attempts), 0);
  server_.Set({});
  EXPECT_TRUE(Eventually([&] { return process.Held().empty(); }));
}

TEST_F(SharedStoreTest, ReadOnlyTakesAFeatureMadeAgain) {
  server_.Set({"ling:7"});
  Process process(&server_, true);
  json old = F("ling:7"), again = F("new:1");
  again["key"] = "ling";
  // A store appends what it adds.
  server_.SetText(json::array({old, again}).dump());
  EXPECT_TRUE(Eventually([&] { return process.Held() == Set{"new:1"}; }));
}

}  // namespace
}  // namespace featurehub::internal

namespace featurehub::testing {
namespace {

struct MemoryStore : FeatureStore {
  MemoryStore(std::string value, bool is_shared, int version)
      : features(nlohmann::json::array(
            {Feature("1", "kwong", version, "STRING", std::move(value))})),
        is_shared(is_shared) {}
  absl::Status Attach(const FeatureStoreTarget& target) override {
    read_only = target.read_only;
    environment = target.environment_id;
    if (is_shared && target.read_only) {
      target.repository->impl().ReplaceWithStored(features);
    } else {
      target.repository->NotifyFeatures(features, FeatureSource::kStore);
    }
    return absl::OkStatus();
  }
  void Close() override { ++closes; }
  bool shared() const override { return is_shared; }
  nlohmann::json features;
  bool is_shared;
  bool read_only = false;
  std::string environment;
  int closes = 0;
};

TEST(ReadOnly, ConfigurationAndOrder) {
  ::setenv("FEATUREHUB_EDGE_URL", "http://127.0.0.1:1", 1);
  ::setenv("FEATUREHUB_CONNECT_TYPE", "keep-silent", 1);
  const auto shared = std::make_shared<MemoryStore>("shared", true, 1);
  const auto other = std::make_shared<MemoryStore>("other", false, 9);
  ProviderOptions options;
  options.read_only = true;
  options.stores = {shared, other};
  options.log = [](LogLevel, std::string_view) {};
  EXPECT_FALSE(FeatureHubProvider::Create(options).ok());  // no key
  for (const char* const bad :
       {"default/isaan/lingorm", "ling*orm", "default//ling*orm"}) {
    options.api_key = bad;
    EXPECT_FALSE(FeatureHubProvider::Create(options).ok()) << bad;
  }
  options.api_key = "";
  ::setenv("FEATUREHUB_SERVER_API_KEY", kServerKey, 1);
  EXPECT_FALSE(FeatureHubProvider::Create(options).ok());
  ::setenv("FEATUREHUB_CLIENT_API_KEY", kClientKey, 1);
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_EQ(Read(*provider, "kwong", User("ling")), "shared");
  EXPECT_TRUE(shared->read_only);
  EXPECT_EQ(shared->environment, "isaan");

  options.stores = {other};
  EXPECT_FALSE(FeatureHubProvider::Create(options).ok());
  options.stores = {shared, shared};
  EXPECT_FALSE(FeatureHubProvider::Create(options).ok());
  // It has to be asked for.
  ::unsetenv("FEATUREHUB_EDGE_URL");
  options.stores = {shared};
  options.read_only = false;
  options.api_key = kClientKey;
  EXPECT_FALSE(FeatureHubProvider::Create(options).ok());
}

TEST(Stores, StayAttachedAfterATimeout) {
  struct Late : FeatureStore {
    absl::Status Attach(const FeatureStoreTarget& target) override {
      repository = target.repository;
      return absl::OkStatus();
    }
    void Close() override { ++closes; }
    std::shared_ptr<FeatureRepository> repository;
    int closes = 0;
  };
  TestServer server(
      [](const Request&, int, TestServer::Reply& r) { r.Send(503); });
  const auto store = std::make_shared<Late>();
  ProviderOptions options = PollingOptions(server, 60s);
  options.stores = {store};
  options.wait_for_ready = 100ms;
  const auto provider = Make(options);
  EventLog log(*provider);
  EXPECT_FALSE(provider->Init(User("ling")).ok());
  EXPECT_EQ(store->closes, 0);
  store->repository->NotifyFeatures(
      nlohmann::json::array({Feature("1", "kwong", 1, "STRING", "pastry")}),
      FeatureSource::kStore);
  EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
  EXPECT_EQ(log.events(), (std::vector<std::string>{"ERROR GENERAL", "READY"}));
  EXPECT_TRUE(provider->Shutdown().ok());
  EXPECT_EQ(store->closes, 1);
}

// One store given to two providers: the second is refused it, and must not
// close it.
TEST(Stores, AreOnlyClosedByTheProviderTheyAreAttachedTo) {
  struct Once : FeatureStore {
    absl::Status Attach(const FeatureStoreTarget&) override {
      if (attached) return absl::FailedPreconditionError("used already");
      attached = true;
      return absl::OkStatus();
    }
    void Close() override { ++closes; }
    bool attached = false;
    int closes = 0;
  };
  TestServer server([](const Request&, int, TestServer::Reply& r) {
    r.Send(200, Body(nlohmann::json::array(
                    {Feature("1", "kwong", 1, "STRING", "pastry")})));
  });
  const auto store = std::make_shared<Once>();
  ProviderOptions options = PollingOptions(server, 60s);
  options.stores = {store};
  const auto first = Make(options);
  const auto second = Make(options);
  ASSERT_TRUE(first->Init(User("ling")).ok());
  ASSERT_TRUE(second->Init(User("orm")).ok());
  EXPECT_TRUE(second->Shutdown().ok());
  EXPECT_EQ(store->closes, 0);
  EXPECT_TRUE(first->Shutdown().ok());
  EXPECT_EQ(store->closes, 1);
}

// What the Redis and Memcache stores are, with a server the test controls.
struct FakeSharedStore : FeatureStore {
  explicit FakeSharedStore(internal::FakeServer* server)
      : store({"fake", "featurehub", 1ms, 3, 20ms},
              [server](const std::string&) {
                return std::make_unique<internal::FakeBackend>(server);
              }) {}
  absl::Status Attach(const FeatureStoreTarget& target) override {
    return store.Attach(target);
  }
  void Close() override { store.Close(); }
  internal::SharedStore store;
};

// Conformance replaced-connection-starts-afresh: a store works again once the
// provider is shut down and initialised again, however the first stopped.
TEST(Stores, WorkAgainWithTheNextConnection) {
  for (const int stopped_by : {403, 236, 0}) {
    for (const bool before_any : {false, true}) {
      if (before_any && stopped_by != 403) continue;
      SCOPED_TRACE(stopped_by);
      SCOPED_TRACE(before_any);
      std::atomic<int> status{before_any ? 403 : 200};
      std::atomic<int> version{1};
      std::atomic<int> sent{0};
      TestServer server([&](const Request&, int, TestServer::Reply& r) {
        // Once: another full set would remove what another process stored.
        const int next = version;
        if (status == 200 && sent.exchange(next) == next) return r.Send(304);
        r.Send(status, Body(internal::Fs({"ling:" + std::to_string(next)})));
      });
      internal::FakeServer shared;
      ProviderOptions options = PollingOptions(server, 20ms);
      options.stores = {std::make_shared<FakeSharedStore>(&shared)};
      const auto provider = Make(options);
      const auto nobody = openfeature::EvaluationContext::Builder().Build();
      EXPECT_EQ(provider->Init(nobody).ok(), !before_any);
      if (stopped_by != 0) {
        status = stopped_by;
        ASSERT_TRUE(Eventually([&] {
          return provider->connection_failed() || provider->environment_stale();
        }));
      }
      ASSERT_TRUE(provider->Shutdown().ok());

      status = 200;
      version = 2;
      ASSERT_TRUE(provider->Init(nobody).ok());
      EXPECT_TRUE(Eventually([&] { return shared.Held() == internal::Set{"ling:2"}; }));
      shared.Set({"ling:2", "tofu:1"});
      EXPECT_TRUE(Eventually([&] {
        return (*provider->GetStringEvaluation("tofu", "", nobody))
                   ->GetErrorCode() != openfeature::ErrorCode::kFlagNotFound;
      }));
      ASSERT_TRUE(provider->Shutdown().ok());
    }
  }
}

// A store that is slow to attach, or to close, for the session it was in when
// the provider was shut down and initialised again on another thread.
struct SlowStore : FeatureStore {
  absl::Status Attach(const FeatureStoreTarget& target) override {
    std::unique_lock<std::mutex> lock(mutex);
    const int number = ++attaches;
    attached_to = target.repository;
    changed.notify_all();
    if (number == 1 && slow_to_attach) {
      changed.wait_for(lock, 5s, [this] { return closes > 0; });
      changed.wait_for(lock, 300ms, [this] { return attaches > 1; });
    }
    return absl::OkStatus();
  }
  void Close() override {
    std::unique_lock<std::mutex> lock(mutex);
    attached_to = nullptr;
    const int number = ++closes;
    changed.notify_all();
    if (number == 1 && slow_to_close) {
      changed.wait_for(lock, 300ms, [this] { return attaches > 1; });
    }
  }
  bool Reached(int SlowStore::*count) {
    std::unique_lock<std::mutex> lock(mutex);
    return changed.wait_for(lock, 5s, [&] { return this->*count > 0; });
  }
  std::mutex mutex;
  std::condition_variable changed;
  bool slow_to_attach = false;
  bool slow_to_close = false;
  int attaches = 0;
  int closes = 0;
  std::shared_ptr<FeatureRepository> attached_to;
};

TEST(Stores, AreNotClosedForTheSessionBefore) {
  for (const bool attaching : {true, false}) {
    SCOPED_TRACE(attaching);
    std::atomic<int> status{attaching ? 200 : 403};
    TestServer server([&](const Request&, int, TestServer::Reply& r) {
      r.Send(status, Body(internal::Fs({"ling:1"})));
    });
    const auto first = std::make_shared<SlowStore>();
    const auto second = std::make_shared<SlowStore>();
    first->slow_to_attach = attaching;
    first->slow_to_close = !attaching;
    ProviderOptions options = PollingOptions(server, 60s);
    options.wait_for_ready = 5s;
    options.stores = {first, second};
    const auto provider = Make(options);
    const auto nobody = openfeature::EvaluationContext::Builder().Build();
    std::thread before([&] { EXPECT_FALSE(provider->Init(nobody).ok()); });
    // It is attaching them, or closing them as it was rejected.
    EXPECT_TRUE(first->Reached(attaching ? &SlowStore::attaches
                                         : &SlowStore::closes));
    status = 200;
    ASSERT_TRUE(provider->Shutdown().ok());
    EXPECT_TRUE(provider->Init(nobody).ok());
    before.join();
    EXPECT_NE(first->attached_to, nullptr);
    EXPECT_NE(second->attached_to, nullptr);
    EXPECT_EQ(first->attached_to, second->attached_to);
    ASSERT_TRUE(provider->Shutdown().ok());
    EXPECT_EQ(first->attached_to, nullptr);
    EXPECT_EQ(second->attached_to, nullptr);
  }
}

// The same on one thread: a listener does it as the first is attached, and is
// told once all of them are.
TEST(Stores, ReplacedFromAListenerWhileAttaching) {
  struct Rejecting : SlowStore {
    absl::Status Attach(const FeatureStoreTarget& target) override {
      const absl::Status status = SlowStore::Attach(target);
      if (attaches == 1) target.repository->NotifyFailure("rejected");
      return status;
    }
  };
  TestServer server([](const Request&, int, TestServer::Reply& r) {
    r.Send(200, Body(internal::Fs({"ling:1"})));
  });
  const auto first = std::make_shared<Rejecting>();
  const auto second = std::make_shared<SlowStore>();
  ProviderOptions options = PollingOptions(server, 60s);
  options.stores = {first, second};
  const auto provider = Make(options);
  const auto nobody = openfeature::EvaluationContext::Builder().Build();
  provider->AddConnectionEventListener([&](ConnectionEvent) {
    EXPECT_TRUE(provider->Shutdown().ok());
    EXPECT_TRUE(provider->Init(nobody).ok());
  });
  EXPECT_FALSE(provider->Init(nobody).ok());
  EXPECT_TRUE(provider->IsReady());
  EXPECT_NE(first->attached_to, nullptr);
  EXPECT_EQ(first->attached_to, second->attached_to);
  EXPECT_EQ(first->attaches, 2);
  EXPECT_EQ(second->attaches, 2);
  ASSERT_TRUE(provider->Shutdown().ok());
  EXPECT_EQ(first->attached_to, nullptr);
  EXPECT_EQ(second->attached_to, nullptr);
}

// A listener waits for another thread that replaces the connection: told on a
// store's own thread, and as a store is attached.
TEST(Stores, AListenerThatWaitsForAnotherThread) {
  struct Rejecting : SlowStore {
    absl::Status Attach(const FeatureStoreTarget& target) override {
      const absl::Status status = SlowStore::Attach(target);
      if (attaches == 1) target.repository->NotifyFailure("rejected");
      return status;
    }
  };
  for (const bool attaching : {false, true}) {
    SCOPED_TRACE(attaching);
    TestServer server([](const Request&, int, TestServer::Reply& r) {
      r.Send(200, Body(internal::Fs({"ling:1"})));
    });
    internal::FakeServer shared;
    ProviderOptions options = PollingOptions(server, 60s);
    options.wait_for_ready = 5s;
    const auto rejecting = std::make_shared<Rejecting>();
    if (attaching) {
      options.stores = {rejecting};
    } else {
      options.stores = {std::make_shared<FakeSharedStore>(&shared)};
    }
    const auto provider = Make(options);
    const auto nobody = openfeature::EvaluationContext::Builder().Build();
    std::atomic<int> told{0};
    std::atomic<bool> done{false};
    const auto replace = [&] {
      if (told++ > 0) return;
      const auto start = std::chrono::steady_clock::now();
      const auto finished = std::make_shared<std::atomic<bool>>(false);
      std::thread([&, finished] {
        EXPECT_TRUE(provider->Shutdown().ok());
        (void)provider->Init(nobody);
        *finished = true;
      }).detach();
      EXPECT_TRUE(Eventually([&] { return finished->load(); }));
      EXPECT_LT(std::chrono::steady_clock::now() - start, 4s);
      done = true;
    };
    if (attaching) {
      provider->AddConnectionEventListener([&](ConnectionEvent) { replace(); });
      EXPECT_FALSE(provider->Init(nobody).ok());
    } else {
      provider->AddEventListener([&](const ProviderEvent& event) {
        if (event.type == ProviderEventType::kConfigurationChanged) replace();
      });
      ASSERT_TRUE(provider->Init(nobody).ok());
      ASSERT_TRUE(Eventually(
          [&] { return shared.Held() == internal::Set{"ling:1"}; }));
      shared.Set({"ling:1", "tofu:1"});
    }
    EXPECT_TRUE(Eventually([&] { return done.load(); }));
    EXPECT_TRUE(provider->IsReady());
    if (attaching) EXPECT_NE(rejecting->attached_to, nullptr);
    ASSERT_TRUE(provider->Shutdown().ok());
  }
}

TEST(Stores, AreClosedOnRejectionAndShutdown) {
  struct Empty : MemoryStore {
    Empty() : MemoryStore("", true, 1) {}
    absl::Status Attach(const FeatureStoreTarget&) override {
      return absl::OkStatus();
    }
  };
  TestServer server(
      [](const Request&, int, TestServer::Reply& r) { r.Send(401); });
  const auto store = std::make_shared<Empty>();
  ProviderOptions options = PollingOptions(server, 60s);
  options.stores = {store};
  const auto provider = Make(options);
  EXPECT_FALSE(provider->Init(User("ling")).ok());
  EXPECT_EQ(store->closes, 1);
}

}  // namespace
}  // namespace featurehub::testing
