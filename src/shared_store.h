#ifndef FEATUREHUB_SRC_SHARED_STORE_H_
#define FEATUREHUB_SRC_SHARED_STORE_H_

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "featurehub/store.h"
#include "src/thread_util.h"

// What the Redis and Memcache stores have in common (feature-store.yaml in
// featurehub-sdk-docs, redis_store and memcache_store). Several processes share
// one copy of an environment's features, whichever language they are written in.
namespace featurehub::internal {

// Identifies a set of features by their ids and versions.
std::string ShaOfVersions(
    std::vector<std::pair<std::string, int64_t>> versions);
std::string FeaturesSha(const std::vector<nlohmann::json>& features);

// The features in the text a store holds: nullopt if it is not a JSON array, or
// has entries of which none is a valid feature. Those that are not are left out.
std::optional<std::vector<nlohmann::json>> ParseStored(std::string_view text);

struct Stored {
  bool unchanged = false;  // the SHA is the one asked about
  // nullopt if there are none, or they cannot be read.
  std::optional<std::vector<nlohmann::json>> features;
  std::string sha;  // of the features
};

// Where the features are kept. Used by one thread. An error means the
// connection is no longer usable, and the next call makes another.
class SharedBackend {
 public:
  enum class Written { kYes, kConflict, kTooLarge };

  virtual ~SharedBackend() = default;

  // Only sends commands that read.
  virtual absl::StatusOr<Stored> Read(
      const std::optional<std::string>& last_sha) = 0;

  // Reads what is to be replaced. Then either Write, which replaces it if no
  // other process has written since, or Abandon.
  virtual absl::StatusOr<Stored> BeginWrite() = 0;
  virtual absl::StatusOr<Written> Write(const std::string& features,
                                        const std::string& sha) = 0;
  virtual absl::Status Abandon() { return absl::OkStatus(); }

  // Whether the last call used a connection made before it. The server may have
  // closed that long ago, so an error says nothing about the server.
  virtual bool used_old_connection() const = 0;
};

struct SharedStoreOptions {
  std::string name;  // for messages
  std::string prefix;
  std::chrono::milliseconds backoff;
  int retry_update_count;
  // 5 minutes, or 5 seconds in a read-only provider.
  std::optional<std::chrono::milliseconds> refresh_interval;
};

absl::Status CheckSharedStoreOptions(const SharedStoreOptions& options);

class SharedStore {
 public:
  // Given "<prefix>_<environment id>".
  using BackendFactory =
      std::function<absl::StatusOr<std::unique_ptr<SharedBackend>>(
          const std::string& key)>;

  SharedStore(SharedStoreOptions options, BackendFactory factory);
  ~SharedStore();

  absl::Status Attach(const FeatureStoreTarget& target);
  void Close();
  bool connected() const;

 private:
  class Worker;
  const SharedStoreOptions options_;
  const BackendFactory factory_;
  mutable std::mutex mutex_;
  std::shared_ptr<Worker> worker_;
  WorkerThread thread_;
};

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_SHARED_STORE_H_
