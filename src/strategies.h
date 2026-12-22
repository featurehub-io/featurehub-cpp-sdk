#ifndef FEATUREHUB_SRC_STRATEGIES_H_
#define FEATUREHUB_SRC_STRATEGIES_H_

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "featurehub/feature.h"
#include "src/js.h"

namespace featurehub::internal {

// What an evaluation context supplies for one attribute.
struct AttributeValue {
  bool is_list = false;
  std::vector<Scalar> values;  // exactly one unless is_list
};
using Attributes = std::map<std::string, AttributeValue>;

struct StrategyMatch {
  const RolloutStrategy* strategy;
  bool split;  // a percentage rollout
};

// The first of the feature's strategies that applies to the context.
std::optional<StrategyMatch> MatchStrategies(
    const std::vector<RolloutStrategy>& strategies,
    const std::string& feature_id, const Attributes& context, TimePoint now);

// The key's place in a rollout: 0 to 999,999.
int64_t PercentageOf(const std::string& key, const std::string& feature_id);

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_STRATEGIES_H_
