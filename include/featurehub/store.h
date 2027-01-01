#ifndef FEATUREHUB_STORE_H_
#define FEATUREHUB_STORE_H_

#include <chrono>
#include <memory>
#include <string>

#include "absl/status/status.h"
#include "featurehub/logger.h"
#include "featurehub/repository.h"

namespace featurehub {

// What a store is attached to.
struct FeatureStoreTarget {
  std::shared_ptr<FeatureRepository> repository;
  std::string api_key;         // "" if there is none
  std::string environment_id;  // from the API key
  bool client_evaluated = false;
  // The provider has no connection to FeatureHub: see
  // ProviderOptions::read_only.
  bool read_only = false;
  // Attach should not wait longer than this for a slow store.
  std::chrono::milliseconds max_wait = std::chrono::seconds(10);
  LogHandler log;
};

// Supplies features before, or without, FeatureHub: a local file, say.
class FeatureStore {
 public:
  virtual ~FeatureStore() = default;

  // Loads the store's features with repository->NotifyFeatures(features,
  // FeatureSource::kStore). An error is logged, and the provider carries on
  // without the store. A provider does this before it connects to FeatureHub.
  // Code that calls it itself has to as well: a store does not learn what the
  // repository was given before.
  virtual absl::Status Attach(const FeatureStoreTarget& target) = 0;
  // A provider calls it once for each time the store is attached, and again if
  // it was called before Attach ended, but not after Attach has given an error:
  // then Attach has to clean up itself. An exception is logged.
  virtual void Close() {}

  // Whether other processes keep this store up to date, so that it can be a
  // read-only provider's only source.
  virtual bool shared() const { return false; }
};

}  // namespace featurehub

#endif  // FEATUREHUB_STORE_H_
