#ifndef FEATUREHUB_REDIS_STORE_H_
#define FEATUREHUB_REDIS_STORE_H_

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "featurehub/store.h"

struct redisContext;  // hiredis's

namespace featurehub {

namespace internal {
class SharedStore;
}

struct RedisStoreOptions {
  std::string host = "localhost";
  int port = 6379;
  std::string username;  // for Redis 6's ACLs
  std::string password;
  int database = 0;
  // For connecting, and for each command.
  std::chrono::milliseconds timeout = std::chrono::seconds(2);
  // Makes the connection in place of host and port: over TLS, say, or a Unix
  // socket. The store frees it. It is called again to reconnect.
  std::function<redisContext*()> connect;

  // The same in every process that shares the features.
  std::string prefix = "featurehub";
  // How often to look for what other processes have written: 5 minutes, or 5
  // seconds in a read_only provider.
  std::optional<std::chrono::milliseconds> refresh_interval;
  // How many times to try to write an update, and how long to wait in between.
  int retry_update_count = 10;
  std::chrono::milliseconds backoff = std::chrono::milliseconds(500);
};

// Shares an environment's features between processes, through Redis. Each
// starts with them, before FeatureHub answers, and gets the updates others
// write even if its own connection to FeatureHub fails. The format is the one
// every FeatureHub SDK uses.
//
// It needs a client-evaluated API key. Redis Cluster is not supported. A process
// that forks has to register its provider after it does.
class RedisFeatureStore : public FeatureStore {
 public:
  static absl::StatusOr<std::shared_ptr<RedisFeatureStore>> Create(
      RedisStoreOptions options = {});
  ~RedisFeatureStore() override;

  absl::Status Attach(const FeatureStoreTarget& target) override;
  void Close() override;
  bool shared() const override { return true; }
  // Whether Redis could be reached when it was last used.
  bool connected() const;

 private:
  explicit RedisFeatureStore(std::unique_ptr<internal::SharedStore> store);
  std::unique_ptr<internal::SharedStore> store_;
};

}  // namespace featurehub

#endif  // FEATUREHUB_REDIS_STORE_H_
