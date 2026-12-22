#include "src/context.h"

#include <algorithm>
#include <any>
#include <limits>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "absl/status/status.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/time/time.h"
#include "src/hash.h"
#include "openfeature/value.h"

namespace featurehub::internal {
namespace {

using openfeature::Value;

enum class Conversion {
  kOther,    // not the type tried
  kNull,     // no value
  kInvalid,  // a value FeatureHub has no equivalent of
  kDone,
};

Conversion FromValue(const Value& value, AttributeValue* out);

template <typename T>
Scalar ToScalar(const T& value) {
  if constexpr (std::is_same_v<T, bool>) {
    return value;
  } else if constexpr (std::is_integral_v<T>) {
    if constexpr (std::is_unsigned_v<T> && sizeof(T) >= sizeof(int64_t)) {
      if (value > static_cast<T>(std::numeric_limits<int64_t>::max())) {
        return static_cast<double>(value);
      }
    }
    return static_cast<int64_t>(value);
  } else if constexpr (std::is_floating_point_v<T>) {
    return static_cast<double>(value);
  } else if constexpr (std::is_same_v<T, absl::Time>) {
    return absl::ToChronoTime(value);
  } else if constexpr (std::is_same_v<T, TimePoint>) {
    return value;
  } else {
    return std::string(value);
  }
}

template <typename T>
bool TryScalarOrList(const std::any& value, AttributeValue* out) {
  if (const T* const scalar = std::any_cast<T>(&value)) {
    if constexpr (std::is_pointer_v<T>) {
      if (*scalar == nullptr) return true;
    }
    out->values.push_back(ToScalar<T>(*scalar));
    return true;
  }
  if (const auto* const list = std::any_cast<std::vector<T>>(&value)) {
    out->is_list = true;
    // By value, for std::vector<bool>.
    for (const T element : *list) {
      if constexpr (std::is_pointer_v<T>) {
        if (element == nullptr) continue;
      }
      out->values.push_back(ToScalar<T>(element));
    }
    return true;
  }
  return false;
}

template <typename... T>
bool TryTypes(const std::any& value, AttributeValue* out) {
  return (TryScalarOrList<T>(value, out) || ...);
}

Conversion FromAny(const std::any& value, AttributeValue* out);

// Adds a list's elements. null ones are left out, and a list in a list is
// invalid.
template <typename Element, typename Convert>
Conversion FromList(const std::vector<Element>& list, Convert convert,
                    AttributeValue* out) {
  out->is_list = true;
  for (const Element& element : list) {
    AttributeValue one;
    const Conversion result = convert(element, &one);
    if (result == Conversion::kNull) continue;
    if (result != Conversion::kDone || one.is_list) return Conversion::kInvalid;
    out->values.push_back(std::move(one.values.front()));
  }
  return Conversion::kDone;
}

Conversion FromValue(const Value& value, AttributeValue* out) {
  if (value.IsNull()) return Conversion::kNull;
  if (value.IsList()) return FromList(*value.AsList(), FromValue, out);
  if (value.IsBool()) {
    out->values.emplace_back(*value.AsBool());
  } else if (value.IsString()) {
    out->values.emplace_back(*value.AsString());
  } else if (value.IsDateTime()) {
    out->values.emplace_back(*value.AsDateTime());
  } else if (value.IsNumber()) {
    // Value does not say which it holds: a whole double is the same as the
    // integer, except beyond what a double holds exactly.
    const double number = *value.AsDouble();
    if (number > -9007199254740992.0 && number < 9007199254740992.0) {
      out->values.emplace_back(number);
    } else if (number >= -9223372036854775808.0 &&
               number < 9223372036854775808.0) {
      out->values.emplace_back(*value.AsInt());
    } else {
      out->values.emplace_back(number);
    }
  } else {
    return Conversion::kInvalid;
  }
  return Conversion::kDone;
}

Conversion FromAny(const std::any& value, AttributeValue* out) {
  if (!value.has_value()) return Conversion::kNull;
  if (const auto* const v = std::any_cast<Value>(&value)) {
    return FromValue(*v, out);
  }
  if (const auto* const v = std::any_cast<std::vector<Value>>(&value)) {
    return FromList(*v, FromValue, out);
  }
  if (const auto* const v = std::any_cast<std::vector<std::any>>(&value)) {
    return FromList(*v, FromAny, out);
  }
  if (TryTypes<std::string, bool, int, double, long, long long, unsigned,
               unsigned long, unsigned long long, float, long double, short,
               unsigned short, signed char, unsigned char, std::string_view,
               const char*, char*, TimePoint, absl::Time>(value, out)) {
    return out->values.empty() && !out->is_list ? Conversion::kNull
                                                : Conversion::kDone;
  }
  return Conversion::kInvalid;
}

// FeatureHub's own attributes are recognised in any case.
std::string AttributeName(const std::string& name) {
  const std::string lower = absl::AsciiStrToLower(name);
  if (lower == "targetingkey") return "userkey";
  for (const std::string_view known :
       {"userkey", "session", "device", "platform", "country", "version"}) {
    if (lower == known) return lower;
  }
  return name;
}

}  // namespace

absl::StatusOr<Attributes> MapEvaluationContext(
    const openfeature::EvaluationContext& context) {
  Attributes attributes;
  for (const auto& [name, any] : context.GetAttributes()) {
    AttributeValue value;
    const Conversion result = FromAny(any, &value);
    if (result == Conversion::kNull) continue;
    if (result != Conversion::kDone) {
      return absl::InvalidArgumentError(absl::StrCat(
          "the evaluation context's \"", name,
          "\" is not a string, number, boolean, date-time or list of those"));
    }
    attributes[AttributeName(name)] = std::move(value);
  }
  if (const auto key = context.GetTargetingKey()) {
    attributes["userkey"] = {false, {std::string(*key)}};
  } else if (const auto it = attributes.find("userkey");
             it != attributes.end()) {
    for (Scalar& value : it->second.values) value = JsToString(value);
  }
  return attributes;
}

std::map<std::string, std::vector<std::string>> WireAttributes(
    const Attributes& attributes) {
  std::map<std::string, std::vector<std::string>> wire;
  for (const auto& [name, value] : attributes) {
    if (value.values.empty()) continue;
    std::vector<std::string>& strings = wire[name];
    for (const Scalar& scalar : value.values) {
      strings.push_back(JsToString(scalar));
    }
  }
  return wire;
}

std::string ContextHeader(
    const std::map<std::string, std::vector<std::string>>& attributes) {
  std::vector<std::string> parts;
  for (const auto& [name, values] : attributes) {
    if (values.empty()) continue;
    parts.push_back(absl::StrCat(EncodeUriComponent(name), "=",
                                 EncodeUriComponent(absl::StrJoin(values, ","))));
  }
  std::sort(parts.begin(), parts.end());
  return absl::StrJoin(parts, ",");
}

std::string ContextSha(const std::string& header) {
  return header.empty() ? "0" : Sha256Hex(header);
}

}  // namespace featurehub::internal
