#include "src/strategies.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_join.h"
#include "src/hash.h"
#include "src/regex.h"
#include "src/semver.h"

namespace featurehub::internal {
namespace {

// Judges one element the context supplied. nullopt if the element does not
// convert to the attribute's type: it is then dropped.
using Matcher = std::function<std::optional<bool>(
    const StrategyAttribute& attribute, const Scalar& supplied)>;

template <typename T, typename Test>
bool AnyOf(const std::vector<T>& values, Test test) {
  return std::any_of(values.begin(), values.end(), test);
}

std::vector<std::string> ValueStrings(const StrategyAttribute& attribute) {
  std::vector<std::string> strings;
  for (const nlohmann::json& value : attribute.values) {
    if (!value.is_null()) strings.push_back(JsToString(value));
  }
  return strings;
}

bool RegexMatches(const std::string& pattern, const std::string& text) {
  static auto* const cache = new Cache<Regex>();
  const auto regex = cache->Get(pattern, Regex::CompileJs);
  return regex != nullptr && regex->Search(text);
}

bool MatchStrings(const std::string& conditional,
                  const std::vector<std::string>& values,
                  const std::string& supplied) {
  const auto any = [&values](auto test) { return AnyOf(values, test); };
  if (conditional == "EQUALS") {
    return any([&](const auto& v) { return supplied == v; });
  }
  if (conditional == "NOT_EQUALS") {
    return !any([&](const auto& v) { return supplied == v; });
  }
  if (conditional == "STARTS_WITH") {
    return any([&](const auto& v) { return absl::StartsWith(supplied, v); });
  }
  if (conditional == "ENDS_WITH") {
    return any([&](const auto& v) { return absl::EndsWith(supplied, v); });
  }
  if (conditional == "INCLUDES") {
    return any([&](const auto& v) { return absl::StrContains(supplied, v); });
  }
  if (conditional == "EXCLUDES") {
    return !any([&](const auto& v) { return absl::StrContains(supplied, v); });
  }
  if (conditional == "GREATER") {
    return any([&](const auto& v) { return CompareUtf16(supplied, v) > 0; });
  }
  if (conditional == "GREATER_EQUALS") {
    return any([&](const auto& v) { return CompareUtf16(supplied, v) >= 0; });
  }
  if (conditional == "LESS") {
    return any([&](const auto& v) { return CompareUtf16(supplied, v) < 0; });
  }
  if (conditional == "LESS_EQUALS") {
    return any([&](const auto& v) { return CompareUtf16(supplied, v) <= 0; });
  }
  if (conditional == "REGEX") {
    return any([&](const auto& v) { return RegexMatches(v, supplied); });
  }
  return false;
}

// Applies EQUALS, NOT_EQUALS or an ordering, given each value's order against
// the supplied one (negative if the supplied one is lower).
bool MatchOrders(const std::string& conditional,
                 const std::vector<int>& orders) {
  const auto any = [&orders](auto test) { return AnyOf(orders, test); };
  if (conditional == "EQUALS") return any([](int o) { return o == 0; });
  if (conditional == "NOT_EQUALS") return !any([](int o) { return o == 0; });
  if (conditional == "GREATER") return any([](int o) { return o > 0; });
  if (conditional == "GREATER_EQUALS") return any([](int o) { return o >= 0; });
  if (conditional == "LESS") return any([](int o) { return o < 0; });
  if (conditional == "LESS_EQUALS") return any([](int o) { return o <= 0; });
  return false;
}

std::optional<bool> MatchString(const StrategyAttribute& attribute,
                                const Scalar& supplied) {
  return MatchStrings(attribute.conditional, ValueStrings(attribute),
                      JsToString(supplied));
}

// NUMBER

// Exactly a decimal number: no exponent, white space or ".5".
std::optional<double> ParseStrictNumber(std::string_view text) {
  size_t i = !text.empty() && (text[0] == '+' || text[0] == '-') ? 1 : 0;
  const auto digits = [&text, &i] {
    const size_t start = i;
    while (i < text.size() &&
           absl::ascii_isdigit(static_cast<unsigned char>(text[i]))) {
      ++i;
    }
    return i > start;
  };
  if (!digits()) return std::nullopt;
  if (i < text.size() && (text[i++] != '.' || !digits())) return std::nullopt;
  double number = 0;
  if (i != text.size() || !absl::SimpleAtod(text, &number) ||
      !std::isfinite(number)) {
    return std::nullopt;
  }
  return number;
}

std::optional<double> ToNumber(const Scalar& value) {
  if (const auto* number = std::get_if<double>(&value)) {
    return std::isfinite(*number) ? std::optional(*number) : std::nullopt;
  }
  if (const auto* number = std::get_if<int64_t>(&value)) {
    return static_cast<double>(*number);
  }
  if (const auto* text = std::get_if<std::string>(&value)) {
    return ParseStrictNumber(*text);
  }
  return std::nullopt;
}

std::optional<double> ToNumber(const nlohmann::json& value) {
  if (value.is_number()) return value.get<double>();
  if (value.is_string()) {
    return ParseStrictNumber(value.get_ref<const std::string&>());
  }
  return std::nullopt;
}

std::optional<bool> MatchNumber(const StrategyAttribute& attribute,
                                const Scalar& supplied) {
  const auto number = ToNumber(supplied);
  if (!number) return std::nullopt;
  std::vector<int> orders;
  for (const nlohmann::json& value : attribute.values) {
    if (const auto other = ToNumber(value)) {
      orders.push_back(*number < *other ? -1 : *number > *other ? 1 : 0);
    }
  }
  return MatchOrders(attribute.conditional, orders);
}

// SEMANTIC_VERSION

std::optional<bool> MatchSemver(const StrategyAttribute& attribute,
                                const Scalar& supplied) {
  const auto version = Semver::Parse(JsToString(supplied));
  if (!version) return std::nullopt;
  const std::vector<std::string> values = ValueStrings(attribute);
  if (attribute.conditional == "INCLUDES" ||
      attribute.conditional == "EXCLUDES") {
    static auto* const cache = new Cache<SemverRange>();
    const bool included = AnyOf(values, [&version](const std::string& value) {
      const auto range = cache->Get(value, SemverRange::Parse);
      return range != nullptr && range->Contains(*version);
    });
    return included == (attribute.conditional == "INCLUDES");
  }
  std::vector<int> orders;
  for (const std::string& value : values) {
    if (const auto other = Semver::Parse(value)) {
      orders.push_back(version->Compare(*other));
    }
  }
  return MatchOrders(attribute.conditional, orders);
}

// DATE and DATETIME

std::optional<int64_t> ToDateTime(const Scalar& value) {
  if (const auto* time = std::get_if<TimePoint>(&value)) {
    return ToUnixSeconds(*time);
  }
  if (const auto* text = std::get_if<std::string>(&value)) {
    return ParseIsoDateTime(*text);
  }
  return std::nullopt;
}

std::optional<bool> MatchDate(const StrategyAttribute& attribute,
                              const Scalar& supplied) {
  const auto time = ToDateTime(supplied);
  if (!time) return std::nullopt;
  return MatchStrings(attribute.conditional, ValueStrings(attribute),
                      FormatIsoDate(*time));
}

std::optional<bool> MatchDateTime(const StrategyAttribute& attribute,
                                  const Scalar& supplied) {
  const auto time = ToDateTime(supplied);
  if (!time) return std::nullopt;
  std::vector<std::string> values = ValueStrings(attribute);
  for (std::string& value : values) {
    if (const auto parsed = ParseIsoDateTime(value)) {
      value = FormatIsoDateTime(*parsed);
    }
  }
  return MatchStrings(attribute.conditional, values, FormatIsoDateTime(*time));
}

// BOOLEAN

std::optional<bool> ParseBoolean(std::string_view text) {
  if (absl::EqualsIgnoreCase(text, "true")) return true;
  if (absl::EqualsIgnoreCase(text, "false")) return false;
  return std::nullopt;
}

std::optional<bool> MatchBoolean(const StrategyAttribute& attribute,
                                 const Scalar& supplied) {
  std::optional<bool> boolean;
  if (const auto* value = std::get_if<bool>(&supplied)) {
    boolean = *value;
  } else if (const auto* text = std::get_if<std::string>(&supplied)) {
    boolean = ParseBoolean(*text);
  }
  if (!boolean) return std::nullopt;
  // Only the first value that is a boolean counts.
  for (const nlohmann::json& value : attribute.values) {
    std::optional<bool> first;
    if (value.is_boolean()) {
      first = value.get<bool>();
    } else if (value.is_string()) {
      first = ParseBoolean(value.get_ref<const std::string&>());
    }
    if (!first) continue;
    if (attribute.conditional == "EQUALS") return *boolean == *first;
    if (attribute.conditional == "NOT_EQUALS") return *boolean != *first;
    return false;
  }
  return false;
}

// IP_ADDRESS: IPv4, as the netmask npm package 2.0.2 reads it.

// Reads a number from the front of the text, and removes it: decimal, octal
// (a leading 0) or hex (a leading 0x).
std::optional<uint64_t> TakeIpNumber(std::string_view* text) {
  uint64_t base = 10;
  size_t i = 0;
  if (text->size() > 1 && (*text)[0] == '0') {
    if ((*text)[1] == 'x' || (*text)[1] == 'X') {
      base = 16;
      i = 2;
    } else if (absl::ascii_isdigit(static_cast<unsigned char>((*text)[1]))) {
      base = 8;
      i = 1;
    }
  }
  const size_t start = i;
  uint64_t number = 0;
  for (; i < text->size(); ++i) {
    const auto c = static_cast<unsigned char>((*text)[i]);
    uint64_t digit = 16;
    if (absl::ascii_isdigit(c)) {
      digit = c - '0';
    } else if (absl::ascii_isxdigit(c)) {
      digit = absl::ascii_tolower(c) - 'a' + 10;
    }
    if (digit >= base) break;
    number = number * base + digit;
    if (number > 0xFFFFFFFF) return std::nullopt;
  }
  if (i == start) return std::nullopt;
  text->remove_prefix(i);
  return number;
}

// A dotted quad, or the short forms a.b.c (c is 16 bits), a.b and a.
std::optional<uint32_t> ParseIpAddress(std::string_view text) {
  std::vector<uint64_t> parts;
  while (!text.empty() && parts.size() < 4) {
    if (!parts.empty()) {
      if (text[0] != '.') return std::nullopt;
      text.remove_prefix(1);
    }
    const auto number = TakeIpNumber(&text);
    if (!number) return std::nullopt;
    parts.push_back(*number);
  }
  if (!text.empty() || parts.empty()) return std::nullopt;
  uint64_t address = 0;
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    if (parts[i] > 0xFF) return std::nullopt;
    address = address << 8 | parts[i];
  }
  const size_t last_bits = 8 * (5 - parts.size());
  if (parts.back() >= uint64_t{1} << last_bits) return std::nullopt;
  return static_cast<uint32_t>(address << last_bits | parts.back());
}

struct IpBlock {
  uint32_t network;
  uint32_t mask;
  bool Contains(uint32_t address) const { return (address & mask) == network; }
  uint32_t last() const { return network | ~mask; }
};

std::optional<IpBlock> ParseIpBlock(std::string_view text) {
  const size_t slash = text.find('/');
  std::string_view mask_text;
  if (slash != std::string_view::npos) {
    mask_text = text.substr(slash + 1);
    mask_text = mask_text.substr(0, mask_text.find('/'));
  }
  uint32_t mask = 0xFFFFFFFF;
  if (absl::StrContains(mask_text, '.')) {
    const auto parsed = ParseIpAddress(mask_text);
    // The ones must all come first.
    if (!parsed || (~*parsed & (~*parsed + 1)) != 0) return std::nullopt;
    mask = *parsed;
  } else if (!mask_text.empty()) {
    // The number is read as parseInt does: what follows it is ignored.
    mask_text = absl::StripLeadingAsciiWhitespace(mask_text);
    size_t length = 0;
    while (length < mask_text.size() &&
           absl::ascii_isdigit(static_cast<unsigned char>(mask_text[length]))) {
      ++length;
    }
    int bits = 0;
    if (!absl::SimpleAtoi(mask_text.substr(0, length), &bits) || bits > 32) {
      return std::nullopt;
    }
    mask = bits == 0 ? 0 : 0xFFFFFFFF << (32 - bits);
  }
  const auto address = ParseIpAddress(text.substr(0, slash));
  if (!address) return std::nullopt;
  return IpBlock{*address & mask, mask};
}

std::optional<bool> MatchIpAddress(const StrategyAttribute& attribute,
                                   const Scalar& supplied) {
  const auto block = ParseIpBlock(JsToString(supplied));
  if (!block) return std::nullopt;
  const bool includes = attribute.conditional == "EQUALS" ||
                        attribute.conditional == "INCLUDES";
  if (!includes && attribute.conditional != "NOT_EQUALS" &&
      attribute.conditional != "EXCLUDES") {
    return false;
  }
  bool all_valid = true;
  for (const std::string& value : ValueStrings(attribute)) {
    const auto other = ParseIpBlock(value);
    if (!other) {
      all_valid = false;
    } else if (other->Contains(block->network) &&
               other->Contains(block->last())) {
      return includes;
    }
  }
  // An address cannot be said to be outside a block that cannot be read.
  return !includes && all_valid;
}

// The algorithm

const Matcher* FindMatcher(const std::string& type) {
  static const auto* const matchers = new std::map<std::string, Matcher>{
      {"STRING", MatchString},      {"NUMBER", MatchNumber},
      {"DATE", MatchDate},          {"DATETIME", MatchDateTime},
      {"BOOLEAN", MatchBoolean},    {"SEMANTIC_VERSION", MatchSemver},
      {"IP_ADDRESS", MatchIpAddress}};
  const auto it = matchers->find(type);
  return it == matchers->end() ? nullptr : &it->second;
}

bool AttributeMatches(const StrategyAttribute& attribute,
                      const Attributes& context, TimePoint now) {
  const Matcher* const matcher = FindMatcher(attribute.type);
  if (matcher == nullptr) return false;

  const auto it = context.find(attribute.field_name);
  std::vector<Scalar> supplied;
  if (it != context.end()) supplied = it->second.values;
  const bool absent =
      it == context.end() ||
      (supplied.empty() && absl::EqualsIgnoreCase(attribute.field_name, "now"));
  if (absent && (attribute.type == "DATE" || attribute.type == "DATETIME")) {
    supplied = {now};
  }

  // NOT_EQUALS and EXCLUDES ask that none of the user's values is excluded, so
  // they need every element to match; the others need one.
  const bool every = attribute.conditional == "NOT_EQUALS" ||
                     attribute.conditional == "EXCLUDES";
  bool converted = false;
  for (const Scalar& element : supplied) {
    const std::optional<bool> matched = (*matcher)(attribute, element);
    if (!matched) continue;
    converted = true;
    if (*matched != every) return *matched;
  }
  return converted && every;
}

bool AttributesMatch(const RolloutStrategy& strategy, const Attributes& context,
                     TimePoint now) {
  return std::all_of(strategy.attributes.begin(), strategy.attributes.end(),
                     [&](const StrategyAttribute& attribute) {
                       return AttributeMatches(attribute, context, now);
                     });
}

std::string Join(const AttributeValue& value) {
  return absl::StrJoin(value.values, ",", [](std::string* out, const Scalar& v) {
    out->append(JsToString(v));
  });
}

bool JsTruthy(const AttributeValue& value) {
  if (value.is_list) return true;
  struct Visitor {
    bool operator()(const std::string& v) const { return !v.empty(); }
    bool operator()(double v) const { return v != 0 && !std::isnan(v); }
    bool operator()(int64_t v) const { return v != 0; }
    bool operator()(bool v) const { return v; }
    bool operator()(TimePoint) const { return true; }
  };
  return !value.values.empty() && std::visit(Visitor{}, value.values.front());
}

std::string DefaultPercentageKey(const Attributes& context) {
  for (const char* const name : {"session", "userkey"}) {
    const auto it = context.find(name);
    if (it != context.end()) return Join(it->second);
  }
  return "";
}

std::string PercentageKey(const Attributes& context,
                          const std::string& default_key,
                          const std::vector<std::string>& names) {
  if (names.empty()) return default_key;
  return absl::StrJoin(
      names, "$", [&context](std::string* out, const std::string& name) {
        const auto it = context.find(name);
        out->append(it != context.end() && JsTruthy(it->second)
                        ? Join(it->second)
                        : "<none>");
      });
}

}  // namespace

int64_t PercentageOf(const std::string& key, const std::string& feature_id) {
  return static_cast<int64_t>(Murmur3(key + feature_id) / 4294967296.0 *
                              1000000);
}

std::optional<StrategyMatch> MatchStrategies(
    const std::vector<RolloutStrategy>& strategies,
    const std::string& feature_id, const Attributes& context, TimePoint now) {
  const std::string default_key = DefaultPercentageKey(context);
  // How much of the rollout earlier strategies have used, by percentage key.
  std::map<std::string, int64_t> used;
  for (const RolloutStrategy& strategy : strategies) {
    const bool has_attributes = !strategy.attributes.empty();
    if (strategy.percentage == 0) {
      if (has_attributes && AttributesMatch(strategy, context, now)) {
        return StrategyMatch{&strategy, false};
      }
      continue;
    }
    if (default_key.empty() && strategy.percentage_attributes.empty()) continue;
    const std::string key =
        PercentageKey(context, default_key, strategy.percentage_attributes);
    const int64_t place = PercentageOf(key, feature_id);
    int64_t& base = used[key];
    // Strategies that are only a percentage stack; one with attributes stands
    // alone.
    if (has_attributes) {
      if (place <= strategy.percentage &&
          AttributesMatch(strategy, context, now)) {
        return StrategyMatch{&strategy, true};
      }
    } else {
      base += strategy.percentage;
      if (place <= base) return StrategyMatch{&strategy, true};
    }
  }
  return std::nullopt;
}

}  // namespace featurehub::internal
