#ifndef FEATUREHUB_STORE_H_
#define FEATUREHUB_STORE_H_

#include "absl/status/status.h"
#include "featurehub/repository.h"

namespace featurehub {

// Supplies features before, or without, FeatureHub: a local file, say.
class FeatureStore {
 public:
  virtual ~FeatureStore() = default;

  // Loads the store's features with repository.NotifyFeatures(features,
  // FeatureSource::kStore). An error is logged, and the provider carries on
  // without the store.
  virtual absl::Status Attach(FeatureRepository& repository) = 0;
  virtual void Close() {}
};

}  // namespace featurehub

#endif  // FEATUREHUB_STORE_H_
