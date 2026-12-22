#include "featurehub/feature.h"

#include <limits>
#include <utility>

#include "src/js.h"

namespace featurehub {
namespace {

using nlohmann::json;

const json* Find(const json& object, const char* name) {
  const auto it = object.find(name);
  return it == object.end() || it->is_null() ? nullptr : &*it;
}

std::string StringOr(const json& object, const char* name) {
  const json* const value = Find(object, name);
  return value != nullptr && value->is_string() ? value->get<std::string>()
                                                : "";
}

std::optional<int64_t> ToInteger(const json* value) {
  if (value == nullptr || !value->is_number()) return std::nullopt;
  if (value->is_number_integer() && !value->is_number_unsigned()) {
    return value->get<int64_t>();
  }
  const double number = value->get<double>();
  // 2^63 is the first double that does not fit.
  if (!(number > -9223372036854775808.0 && number < 9223372036854775808.0)) {
    return std::nullopt;
  }
  return value->is_number_unsigned() ? value->get<int64_t>()
                                     : static_cast<int64_t>(number);
}

// Lists may be null or absent, which mean empty. Anything malformed becomes an
// attribute that never matches, rather than one that is ignored.
StrategyAttribute ParseAttribute(const json& value) {
  StrategyAttribute attribute;
  if (!value.is_object()) return attribute;
  attribute.conditional = StringOr(value, "conditional");
  attribute.field_name = StringOr(value, "fieldName");
  attribute.type = StringOr(value, "type");
  if (const json* const values = Find(value, "values")) {
    if (values->is_array()) {
      attribute.values = values->get<std::vector<json>>();
    } else {
      attribute.type.clear();
    }
  }
  return attribute;
}

RolloutStrategy ParseStrategy(const json& value) {
  RolloutStrategy strategy;
  strategy.id = StringOr(value, "id");
  if (const json* const v = Find(value, "value")) strategy.value = *v;
  strategy.percentage = ToInteger(Find(value, "percentage")).value_or(0);
  if (const json* const names = Find(value, "percentageAttributes");
      names != nullptr && names->is_array()) {
    for (const json& name : *names) {
      if (!name.is_null()) {
        strategy.percentage_attributes.push_back(internal::JsToString(name));
      }
    }
  }
  if (const json* const attributes = Find(value, "attributes")) {
    if (attributes->is_array()) {
      for (const json& attribute : *attributes) {
        strategy.attributes.push_back(ParseAttribute(attribute));
      }
    } else {
      strategy.attributes.emplace_back();
    }
  }
  return strategy;
}

std::optional<FeatureType> ParseType(const std::string& name) {
  if (name == "BOOLEAN") return FeatureType::kBoolean;
  if (name == "STRING") return FeatureType::kString;
  if (name == "NUMBER") return FeatureType::kNumber;
  if (name == "JSON") return FeatureType::kJson;
  return std::nullopt;
}

}  // namespace

std::string_view ToString(FeatureType type) {
  switch (type) {
    case FeatureType::kBoolean:
      return "BOOLEAN";
    case FeatureType::kString:
      return "STRING";
    case FeatureType::kNumber:
      return "NUMBER";
    case FeatureType::kJson:
      return "JSON";
  }
  return "";
}

std::optional<FeatureState> FeatureState::FromJson(const json& value) {
  if (!value.is_object()) return std::nullopt;
  FeatureState feature;
  feature.id = StringOr(value, "id");
  feature.key = StringOr(value, "key");
  const auto version = ToInteger(Find(value, "version"));
  const auto type = ParseType(StringOr(value, "type"));
  if (feature.key.empty() || !version || !type) {
    return std::nullopt;
  }
  feature.version = *version;
  feature.type = *type;
  const json* const locked = Find(value, "l");
  feature.locked =
      locked != nullptr && locked->is_boolean() && locked->get<bool>();
  if (const json* const v = Find(value, "value")) feature.value = *v;
  if (const json* const v = Find(value, "v"); v != nullptr && v->is_string()) {
    feature.strategy_id = v->get<std::string>();
  }
  if (const json* const fp = Find(value, "fp");
      fp != nullptr && fp->is_object()) {
    for (const auto& [name, property] : fp->items()) {
      if (!property.is_null()) {
        feature.properties[name] = internal::JsToString(property);
      }
    }
  }
  if (const json* const strategies = Find(value, "strategies");
      strategies != nullptr && strategies->is_array()) {
    for (const json& strategy : *strategies) {
      if (strategy.is_object()) {
        feature.strategies.push_back(ParseStrategy(strategy));
      }
    }
  }
  return feature;
}

}  // namespace featurehub
