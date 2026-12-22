#include <gtest/gtest.h>

#include <fstream>
#include <nlohmann/json.hpp>

#include "src/hash.h"
#include "src/strategies.h"

// The conformance suite of rollout-strategies.yaml: a copy of
// featurehub-sdk-docs specs/fixtures/typescript_golden.json.
namespace featurehub::internal {
namespace {

using nlohmann::json;

const json& Fixture() {
  static const auto* const fixture = [] {
    std::ifstream file(FEATUREHUB_FIXTURES "/typescript_golden.json");
    return new json(json::parse(file));
  }();
  return *fixture;
}

Scalar ToScalar(const json& value) {
  if (value.is_boolean()) return value.get<bool>();
  if (value.is_number_integer()) return value.get<int64_t>();
  if (value.is_number()) return value.get<double>();
  return value.get<std::string>();
}

Attributes ToAttributes(const json& context) {
  Attributes attributes;
  for (const auto& [name, value] : context.items()) {
    if (value.is_null()) continue;
    AttributeValue& attribute = attributes[name];
    attribute.is_list = value.is_array();
    for (const json& element : value.is_array() ? value : json::array({value})) {
      if (!element.is_null()) attribute.values.push_back(ToScalar(element));
    }
  }
  return attributes;
}

FeatureState ToFeature(const std::string& id, const json& strategies) {
  return *FeatureState::FromJson({{"id", id},
                                  {"key", "kwong"},
                                  {"version", 1},
                                  {"type", "STRING"},
                                  {"strategies", strategies}});
}

TEST(GoldenFixture, Murmur) {
  ASSERT_EQ(Fixture()["murmur"].size(), 15);
  for (const json& c : Fixture()["murmur"]) {
    EXPECT_EQ(Murmur3(c["key"].get<std::string>()), c["hash"].get<uint32_t>())
        << c;
  }
}

TEST(GoldenFixture, Percentage) {
  ASSERT_EQ(Fixture()["percentage"].size(), 400);
  for (const json& c : Fixture()["percentage"]) {
    EXPECT_EQ(PercentageOf(c["key"], c["id"]), c["value"].get<int64_t>()) << c;
  }
}

TEST(GoldenFixture, Matchers) {
  ASSERT_EQ(Fixture()["matchers"].size(), 9493);
  for (const json& c : Fixture()["matchers"]) {
    const FeatureState feature = ToFeature(
        "fv", {{{"id", "s"},
                {"attributes",
                 {{{"type", c["type"]},
                   {"conditional", c["conditional"]},
                   {"fieldName", "f"},
                   {"values", c["values"]}}}}}});
    const bool matched =
        MatchStrategies(feature.strategies, feature.id,
                        ToAttributes({{"f", c["supplied"]}}),
                        std::chrono::system_clock::now())
            .has_value();
    // "throw" is where TypeScript throws: it must not match.
    EXPECT_EQ(matched, c["result"] == true) << c;
  }
}

TEST(GoldenFixture, Strategies) {
  ASSERT_EQ(Fixture()["apply"].size(), 465);
  for (const json& c : Fixture()["apply"]) {
    const FeatureState feature = ToFeature(c["featureValueId"], c["strategies"]);
    const Attributes context = ToAttributes(c["context"]);
    const auto match = MatchStrategies(feature.strategies, feature.id, context,
                                       std::chrono::system_clock::now());
    if (c["name"] == "empty strategy first") {
      // A TypeScript bug that must not be reproduced: the 100% strategy after
      // the empty one matches anyone with a percentage key.
      EXPECT_EQ(match.has_value(), context.count("userkey") > 0) << c;
      continue;
    }
    ASSERT_EQ(match.has_value(), c["matched"].get<bool>()) << c;
    if (!match) continue;
    EXPECT_EQ(match->strategy->id, c["strategyId"].get<std::string>()) << c;
    EXPECT_EQ(match->strategy->value, c["value"]) << c;
  }
}

}  // namespace
}  // namespace featurehub::internal
