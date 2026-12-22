#ifndef FEATUREHUB_MEMCACHE_STORE_H_
#define FEATUREHUB_MEMCACHE_STORE_H_

#include <chrono>
#include <memory>
#include <optional>
#include <string>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "featurehub/store.h"

namespace featurehub {

namespace internal {
class SharedStore;
}

struct MemcacheStoreOptions {
  // One server, the same in every process that shares the features.
  std::string host = "localhost";
  int port = 11211;
  // For connecting, and for each command.
  std::chrono::milliseconds timeout = std::chrono::seconds(2);

  // The same in every process that shares the features.
  std::string prefix = "featurehub";
  // How often to look for what other processes have written: 5 minutes, or 5
  // seconds in a read_only provider.
  std::optional<std::chrono::milliseconds> refresh_interval;
  // How many times to try to write an update, and how long to wait in between.
  int retry_update_count = 10;
  std::chrono::milliseconds backoff = std::chrono::milliseconds(500);
};

// Shares an environment's features between processes, through Memcache. Each
// starts with them, before FeatureHub answers, and gets the updates others
// write even if its own connection to FeatureHub fails. The format is the one
// every FeatureHub SDK uses.
//
// The features are one item, so they have to fit in Memcache's largest (1 MB
// unless its -I option says otherwise). If it is evicted, FeatureHub's next
// update writes it again.
//
// It needs a client-evaluated API key. TLS and SASL are not supported. A process
// that forks has to register its provider after it does.
class MemcacheFeatureStore : public FeatureStore {
 public:
  static absl::StatusOr<std::shared_ptr<MemcacheFeatureStore>> Create(
      MemcacheStoreOptions options = {});
  ~MemcacheFeatureStore() override;

  absl::Status Attach(const FeatureStoreTarget& target) override;
  void Close() override;
  bool shared() const override { return true; }
  // Whether Memcache could be reached when it was last used.
  bool connected() const;

 private:
  explicit MemcacheFeatureStore(std::unique_ptr<internal::SharedStore> store);
  std::unique_ptr<internal::SharedStore> store_;
};

}  // namespace featurehub

#endif  // FEATUREHUB_MEMCACHE_STORE_H_
