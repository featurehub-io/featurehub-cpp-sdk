#include <arpa/inet.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <hiredis/hiredis.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdlib>
#include <functional>
#include <thread>

#include "featurehub/memcache_store.h"
#include "featurehub/redis_store.h"
#include "src/repository_impl.h"
#include "src/shared_store.h"
#include "test/provider_util.h"

// The stores against real servers, named by TEST_REDIS and TEST_MEMCACHE.
namespace featurehub::testing {
namespace {

using nlohmann::json;

struct Address {
  std::string host;
  int port = 0;
};
std::optional<Address> ServerAt(const char* name) {
  const char* const value = std::getenv(name);
  if (value == nullptr || *value == '\0') return std::nullopt;
  const std::string text = value;
  const size_t colon = text.rfind(':');
  return Address{text.substr(0, colon), std::stoi(text.substr(colon + 1))};
}

// Each test has an environment of its own.
std::string UniqueEnvironment() {
  return "isaan-" + std::to_string(::getpid()) + "-" +
         ::testing::UnitTest::GetInstance()->current_test_info()->name();
}

class RedisStoreTest : public ::testing::Test {
 protected:
  void SetUp() override {
    address_ = ServerAt("TEST_REDIS");
    if (!address_) GTEST_SKIP() << "TEST_REDIS is not set";
    context_ = redisConnect(address_->host.c_str(), address_->port);
    ASSERT_EQ(context_->err, 0) << context_->errstr;
  }
  void TearDown() override {
    if (context_ == nullptr) return;
    Run("DEL %s %s_sha", key().c_str(), key().c_str());
    redisFree(context_);
  }
  template <typename... Arguments>
  std::string Run(const char* format, Arguments... arguments) {
    auto* const reply = static_cast<redisReply*>(
        redisCommand(context_, format, arguments...));
    if (reply == nullptr) return "no reply";
    const std::string text =
        reply->str == nullptr ? "" : std::string(reply->str, reply->len);
    freeReplyObject(reply);
    return text;
  }
  void Store(const json& features) {
    const std::string text = features.dump();
    const std::string sha =
        internal::FeaturesSha(features.get<std::vector<json>>());
    Run("MSET %s %s %s_sha %s", key().c_str(), text.c_str(), key().c_str(),
        sha.c_str());
  }
  std::string key() const { return "featurehub_" + environment_; }

  RedisStoreOptions Options() const {
    RedisStoreOptions options;
    options.host = address_->host;
    options.port = address_->port;
    options.refresh_interval = 50ms;
    options.backoff = 5ms;
    return options;
  }
  ProviderOptions Provider(RedisStoreOptions options) const {
    ProviderOptions provider;
    provider.api_key = "default/" + environment_ + "/ling*orm";
    provider.log = [](LogLevel, std::string_view) {};
    provider.stores = {*RedisFeatureStore::Create(std::move(options))};
    return provider;
  }

  std::optional<Address> address_;
  redisContext* context_ = nullptr;
  const std::string environment_ = UniqueEnvironment();
};

TEST_F(RedisStoreTest, SharesFeatures) {
  std::atomic<int> version{1};
  TestServer server([&version](const Request&, int, TestServer::Reply& r) {
    r.Send(200, Body(json::array({Feature("1", "kwong", version, "STRING",
                                          "หลิงหลิง")})));
  });
  internal::Limits::Get().min_poll_interval_ms = 1;
  ProviderOptions options = Provider(Options());
  options.edge_url = server.url();
  options.mode = ConnectMode::kActivePolling;
  options.poll_interval = 50ms;
  const auto writer = Make(options);
  ASSERT_TRUE(writer->Init(User("ling")).ok());
  ASSERT_TRUE(Eventually([&] { return !Run("GET %s", key().c_str()).empty(); }));
  const json stored = json::parse(Run("GET %s", key().c_str()));
  EXPECT_EQ(stored[0]["value"], "หลิงหลิง");
  EXPECT_EQ(Run("GET %s_sha", key().c_str()),
            internal::FeaturesSha(stored.get<std::vector<json>>()));

  // A process with no FeatureHub gets them, and the changes.
  ProviderOptions reading = Provider(Options());
  reading.read_only = true;
  const auto reader = Make(reading);
  ASSERT_TRUE(reader->Init(User("ling")).ok());
  EXPECT_EQ(Read(*reader, "kwong", User("ling")), "หลิงหลิง");
  EventLog log(*reader);
  version = 2;
  EXPECT_TRUE(Eventually([&] { return !log.events().empty(); }));
  EXPECT_EQ(log.events().front(), "CHANGED kwong");
}

// Another process writes between the read and the write.
TEST_F(RedisStoreTest, OptimisticLocking) {
  Store(json::array({Feature("1", "kwong", 1, "STRING", "a")}));
  std::vector<std::shared_ptr<FeatureRepository>> repositories;
  std::vector<std::shared_ptr<RedisFeatureStore>> stores;
  for (int i = 0; i < 4; ++i) {
    repositories.push_back(std::make_shared<FeatureRepository>());
    RedisStoreOptions options = Options();
    options.retry_update_count = 1000;
    options.backoff = 1ms;
    stores.push_back(*RedisFeatureStore::Create(options));
    FeatureStoreTarget target;
    target.repository = repositories[i];
    target.api_key = "k*";
    target.client_evaluated = true;
    target.environment_id = environment_;
    target.log = [](LogLevel, std::string_view) {};
    ASSERT_TRUE(stores[i]->Attach(target).ok());
  }
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&, i] {
      const std::string id = "f" + std::to_string(i);
      for (int v = 1; v <= 25; ++v) {
        repositories[i]->NotifyFeature(Feature(id, id, v, "NUMBER", v));
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  const auto all_written = [&] {
    const json stored = json::parse(Run("GET %s", key().c_str()));
    int done = 0;
    for (const json& f : stored) done += f["version"] == 25 ? 1 : 0;
    return stored.size() == 5 && done == 4;
  };
  // They keep having to try again, which takes seconds on a busy machine.
  EXPECT_TRUE(Eventually(all_written) || Eventually(all_written) ||
              Eventually(all_written))
      << Run("GET %s", key().c_str());
}

// A user that can only read is enough for a read-only provider.
TEST_F(RedisStoreTest, ReadOnlyOnlyReads) {
  Store(json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
  const std::string user = "reader" + std::to_string(::getpid());
  Run("ACL SETUSER %s on >fiona ~* -@all +get +mget", user.c_str());
  RedisStoreOptions redis = Options();
  redis.username = user;
  redis.password = "fiona";
  ProviderOptions options = Provider(redis);
  options.read_only = true;
  const auto provider = Make(options);
  EXPECT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
  Run("ACL DELUSER %s", user.c_str());
}

TEST_F(RedisStoreTest, ReadOnlyLate) {
  ProviderOptions options = Provider(Options());
  options.read_only = true;
  options.wait_for_ready = 100ms;
  const auto provider = Make(options);
  EventLog log(*provider);
  EXPECT_FALSE(provider->Init(User("ling")).ok());
  Store(json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
  EXPECT_TRUE(Eventually([&] { return provider->IsReady(); }));
  EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
  EXPECT_EQ(log.AtLeast(2),
            (std::vector<std::string>{"ERROR GENERAL", "READY"}));
}

TEST_F(RedisStoreTest, ReconnectsWithTheHook) {
  Store(json::array({Feature("1", "kwong", 1, "STRING", "a")}));
  RedisStoreOptions redis = Options();
  std::atomic<int> connections{0};
  std::atomic<long long> id{0};
  redis.host = "no.such.host";
  redis.connect = [&connections, &id, address = *address_] {
    ++connections;
    redisContext* const context =
        redisConnect(address.host.c_str(), address.port);
    auto* const reply =
        static_cast<redisReply*>(redisCommand(context, "CLIENT ID"));
    if (reply != nullptr) id = reply->integer;
    freeReplyObject(reply);
    return context;
  };
  ProviderOptions options = Provider(redis);
  options.read_only = true;
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  const int before = connections;
  Run("CLIENT KILL ID %lld", id.load());
  Store(json::array({Feature("1", "kwong", 2, "STRING", "b")}));
  EXPECT_TRUE(Eventually(
      [&] { return Read(*provider, "kwong", User("ling")) == "b"; }));
  EXPECT_GT(connections, before);
}

TEST(RedisStore, Options) {
  RedisStoreOptions options;
  options.refresh_interval = 0ms;
  EXPECT_FALSE(RedisFeatureStore::Create(options).ok());
}

// Nothing answers: the provider carries on with FeatureHub.
TEST(RedisStore, OutOfReach) {
  TestServer server([](const Request&, int, TestServer::Reply& r) {
    r.Send(200, Body(json::array({Feature("1", "kwong", 1, "STRING", "pastry")})));
  });
  ProviderOptions options = PollingOptions(server, 60s);
  RedisStoreOptions redis;
  redis.host = "127.0.0.1";
  redis.port = 1;
  MemcacheStoreOptions memcache;
  memcache.host = "127.0.0.1";
  memcache.port = 1;
  options.stores = {*RedisFeatureStore::Create(redis),
                    *MemcacheFeatureStore::Create(memcache)};
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
}

// What a store logs when its server answers everything with `answer`.
std::string LoggedWith(
    const std::string& answer,
    const std::function<std::shared_ptr<FeatureStore>(int port)>& make) {
  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t length = sizeof(address);
  EXPECT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&address), length), 0);
  EXPECT_EQ(::listen(listener, 1), 0);
  ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
  std::thread server([listener, answer] {
    const int client = ::accept(listener, nullptr, nullptr);
    char buffer[1024];
    (void)::recv(client, buffer, sizeof(buffer), 0);
    (void)::send(client, answer.data(), answer.size(), 0);
    ::close(client);
  });
  std::mutex mutex;
  std::string text;
  FeatureStoreTarget target;
  target.repository = std::make_shared<FeatureRepository>();
  target.api_key = kClientKey;
  target.environment_id = "isaan";
  target.client_evaluated = true;
  target.log = [&](LogLevel, std::string_view message) {
    const std::lock_guard<std::mutex> lock(mutex);
    text += message;
  };
  // The client library might write to these itself.
  ::testing::internal::CaptureStdout();
  ::testing::internal::CaptureStderr();
  const auto store = make(ntohs(address.sin_port));
  const bool attached = store->Attach(target).ok();
  store->Close();
  server.join();
  ::close(listener);
  text += ::testing::internal::GetCapturedStdout();
  text += ::testing::internal::GetCapturedStderr();
  EXPECT_TRUE(attached);
  return text;
}

// Conformance errors-in-logs. An old Redis repeats a command it does not know,
// the password included.
TEST(RedisStore, ErrorsDoNotRepeatThePassword) {
  const std::string log = LoggedWith(
      "-ERR unknown command `AUTH`, with args beginning with: `ling`, "
      "`always-wonder`\r\n",
      [](int port) {
        RedisStoreOptions options;
        options.host = "127.0.0.1";
        options.port = port;
        options.password = "always-wonder";
        return *RedisFeatureStore::Create(options);
      });
  EXPECT_THAT(log, ::testing::HasSubstr("ERR"));
  EXPECT_THAT(log, ::testing::Not(::testing::HasSubstr("always-wonder")));
  EXPECT_THAT(log, ::testing::Not(::testing::HasSubstr("AUTH")));
}

TEST(MemcacheStore, ErrorsDoNotRepeatTheKeyOrAddress) {
  const std::string log = LoggedWith(
      "SERVER_ERROR out of memory storing featurehub_isaan\r\n", [](int port) {
        MemcacheStoreOptions options;
        options.host = "127.0.0.1";
        options.port = port;
        return *MemcacheFeatureStore::Create(options);
      });
  EXPECT_THAT(log, ::testing::HasSubstr("SERVER_ERROR"));
  EXPECT_THAT(log, ::testing::Not(::testing::HasSubstr("featurehub_isaan")));

  MemcacheStoreOptions options;
  options.host = "always-wonder.invalid";
  std::mutex mutex;
  std::string text;
  FeatureStoreTarget target;
  target.repository = std::make_shared<FeatureRepository>();
  target.api_key = kClientKey;
  target.environment_id = "isaan";
  target.client_evaluated = true;
  target.max_wait = std::chrono::seconds(10);
  target.log = [&](LogLevel, std::string_view message) {
    const std::lock_guard<std::mutex> lock(mutex);
    text += message;
  };
  const auto store = *MemcacheFeatureStore::Create(options);
  ASSERT_TRUE(store->Attach(target).ok());
  store->Close();
  EXPECT_THAT(text, ::testing::HasSubstr("could not find"));
  EXPECT_THAT(text, ::testing::Not(::testing::HasSubstr("always-wonder")));
}

TEST(RedisStore, AHookThatThrows) {
  TestServer server([](const Request&, int, TestServer::Reply& r) {
    r.Send(200, Body(json::array({Feature("1", "kwong", 1, "STRING", "pastry")})));
  });
  for (const bool standard : {true, false}) {
    ProviderOptions options = PollingOptions(server, 60s);
    RedisStoreOptions redis;
    redis.connect = [standard]() -> redisContext* {
      if (standard) throw std::runtime_error("always wonder");
      throw 7;
    };
    options.stores = {*RedisFeatureStore::Create(redis)};
    const auto provider = Make(options);
    ASSERT_TRUE(provider->Init(User("ling")).ok());
    EXPECT_EQ(Read(*provider, "kwong", User("ling")), "pastry");
  }
}

class MemcacheStoreTest : public ::testing::Test {
 protected:
  void SetUp() override {
    address_ = ServerAt("TEST_MEMCACHE");
    if (!address_) GTEST_SKIP() << "TEST_MEMCACHE is not set";
    Ask("delete " + key() + "\r\n", "\r\n");
  }
  // Sends a request, and returns what comes until `end`.
  std::string Ask(const std::string& request, const std::string& end) const {
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(static_cast<uint16_t>(address_->port));
    ::inet_pton(AF_INET, address_->host.c_str(), &to.sin_addr);
    EXPECT_EQ(::connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)), 0);
    size_t sent = 0;
    while (sent < request.size()) {
      const ssize_t n =
          ::send(s, request.data() + sent, request.size() - sent, 0);
      if (n <= 0) break;
      sent += static_cast<size_t>(n);
    }
    std::string reply;
    char buffer[65536];
    while (reply.size() < end.size() ||
           reply.compare(reply.size() - end.size(), end.size(), end) != 0) {
      const ssize_t n = ::recv(s, buffer, sizeof(buffer), 0);
      if (n <= 0) break;
      reply.append(buffer, static_cast<size_t>(n));
    }
    ::close(s);
    return reply;
  }
  std::string Get() const { return Ask("get " + key() + "\r\n", "END\r\n"); }
  void Store(const std::string& text) const {
    EXPECT_EQ(Ask("set " + key() + " 0 0 " + std::to_string(text.size()) +
                      "\r\n" + text + "\r\n",
                  "\r\n"),
              "STORED\r\n");
  }
  std::string key() const { return "featurehub_" + environment_ + "_features"; }
  MemcacheStoreOptions Options() const {
    MemcacheStoreOptions options;
    options.host = address_->host;
    options.port = address_->port;
    options.refresh_interval = 50ms;
    options.backoff = 1ms;
    return options;
  }
  struct Process {
    std::shared_ptr<FeatureRepository> repository =
        std::make_shared<FeatureRepository>();
    std::shared_ptr<MemcacheFeatureStore> store;
    std::shared_ptr<std::atomic<int>> errors =
        std::make_shared<std::atomic<int>>(0);
  };
  Process Attach(MemcacheStoreOptions options, bool read_only = false) const {
    Process process;
    process.store = *MemcacheFeatureStore::Create(std::move(options));
    FeatureStoreTarget target;
    target.repository = process.repository;
    target.api_key = "k*";
    target.client_evaluated = true;
    target.environment_id = environment_;
    target.read_only = read_only;
    target.log = [errors = process.errors](LogLevel, std::string_view) {
      ++*errors;
    };
    EXPECT_TRUE(process.store->Attach(target).ok());
    return process;
  }

  std::optional<Address> address_;
  const std::string environment_ = UniqueEnvironment();
};

TEST_F(MemcacheStoreTest, Format) {
  const Process process = Attach(Options());
  json features = json::array();
  for (int i = 0; i < 500; ++i) {  // large enough for a client to compress
    const std::string id = "f" + std::to_string(i);
    features.push_back(Feature(id, id, 1, "STRING", "鄺玲玲"));
  }
  process.repository->NotifyFeatures(features);
  ASSERT_TRUE(Eventually([&] { return Get() != "END\r\n"; }));
  const std::string reply = Get();
  const std::string head = reply.substr(0, reply.find("\r\n"));
  EXPECT_EQ(head.rfind("VALUE " + key() + " 0 ", 0), 0) << head;
  const std::string value =
      reply.substr(head.size() + 2, reply.size() - head.size() - 9);
  EXPECT_EQ(json::parse(value), features);
}

TEST_F(MemcacheStoreTest, Contention) {
  Store("[]");
  MemcacheStoreOptions options = Options();
  options.retry_update_count = 1000;
  std::vector<Process> processes;
  for (int i = 0; i < 4; ++i) processes.push_back(Attach(options));
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&processes, i] {
      const std::string id = "f" + std::to_string(i);
      for (int v = 1; v <= 25; ++v) {
        processes[i].repository->NotifyFeature(Feature(id, id, v, "NUMBER", v));
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  for (int i = 0; i < 4; ++i) {
    EXPECT_TRUE(Eventually([&] {
      return internal::ShaOfVersions(
                 processes[i].repository->impl().IdsAndVersions()) ==
             internal::ShaOfVersions(
                 {{"f0", 25}, {"f1", 25}, {"f2", 25}, {"f3", 25}});
    }));
  }
}

TEST_F(MemcacheStoreTest, TooLarge) {
  const Process process = Attach(Options());
  process.repository->NotifyFeatures(json::array(
      {Feature("1", "kwong", 1, "STRING", std::string(3 << 20, 'x'))}));
  ASSERT_TRUE(Eventually([&] { return *process.errors > 0; }));
  EXPECT_EQ(Get(), "END\r\n");
  // It still works afterwards.
  process.repository->NotifyFeatures(
      json::array({Feature("1", "kwong", 2, "STRING", "small")}));
  EXPECT_TRUE(Eventually([&] { return Get() != "END\r\n"; }));
}

TEST_F(MemcacheStoreTest, UnreadableAndReadOnly) {
  Store("null");
  const Process reader = Attach(Options(), true);
  EXPECT_EQ(reader.repository->readiness(), Readiness::kNotReady);
  const Process writer = Attach(Options());
  writer.repository->NotifyFeatures(
      json::array({Feature("1", "kwong", 1, "STRING", "pastry")}));
  EXPECT_TRUE(Eventually(
      [&] { return reader.repository->readiness() == Readiness::kReady; }));
}

TEST(MemcacheStore, RefusesAKeyMemcacheDoesNotAllow) {
  for (const std::string& prefix :
       {std::string("kwong pastry"), std::string(250, 'x'), std::string("หลิง")}) {
    MemcacheStoreOptions options;
    options.prefix = prefix;
    FeatureStoreTarget target;
    target.repository = std::make_shared<FeatureRepository>();
    target.api_key = "k*";
    target.client_evaluated = true;
    target.environment_id = "isaan";
    EXPECT_FALSE(
        (*MemcacheFeatureStore::Create(options))->Attach(target).ok());
  }
}

}  // namespace
}  // namespace featurehub::testing
