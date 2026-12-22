#ifndef FEATUREHUB_INTERCEPTOR_H_
#define FEATUREHUB_INTERCEPTOR_H_

#include <nlohmann/json.hpp>
#include <optional>

#include "featurehub/feature.h"

namespace featurehub {

// Overrides the values of features as they are resolved, for development and
// testing. Interceptors never create a flag: they are only asked about
// features that exist. They are called from whichever threads resolve flags.
class ValueInterceptor {
 public:
  virtual ~ValueInterceptor() = default;

  // The value to use for the feature, or nullopt to leave it alone. A JSON
  // null is a match with no value: the flag resolves to the code default.
  virtual std::optional<nlohmann::json> Intercept(
      const FeatureState& feature) = 0;

  // Whether it also overrides features that are locked in FeatureHub.
  virtual bool AllowLockOverride() const { return true; }
};

}  // namespace featurehub

#endif  // FEATUREHUB_INTERCEPTOR_H_
