#ifndef FEATUREHUB_FEATURE_H_
#define FEATUREHUB_FEATURE_H_

#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace featurehub {

enum class FeatureType { kBoolean, kString, kNumber, kJson };

// The type's name in FeatureHub: BOOLEAN, STRING, NUMBER or JSON.
std::string_view ToString(FeatureType type);

// One condition of a rollout strategy, compared with the evaluation context.
struct StrategyAttribute {
  std::string conditional;
  std::string field_name;
  std::string type;
  std::vector<nlohmann::json> values;
};

struct RolloutStrategy {
  std::string id;
  nlohmann::json value;
  int64_t percentage = 0;  // out of 1,000,000; 0 is no percentage rollout
  std::vector<std::string> percentage_attributes;
  std::vector<StrategyAttribute> attributes;
};

// A feature as FeatureHub delivers it.
struct FeatureState {
  std::string id;
  std::string key;
  bool locked = false;
  int64_t version = 0;
  FeatureType type = FeatureType::kString;
  // null is no value. A JSON feature's value is a string holding JSON text.
  nlohmann::json value;
  // The strategy the server applied to get `value`, if it applied one.
  std::optional<std::string> strategy_id;
  std::map<std::string, std::string> properties;
  std::vector<RolloutStrategy> strategies;

  // Reads FeatureHub's JSON. nullopt if it is not a feature: the id, key,
  // version and type are required.
  static std::optional<FeatureState> FromJson(const nlohmann::json& json);
};

}  // namespace featurehub

#endif  // FEATUREHUB_FEATURE_H_
