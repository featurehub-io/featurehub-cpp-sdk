#include "src/strategies.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <ctime>

// What the golden fixture does not cover (rollout-strategies.yaml).
namespace featurehub::internal {
namespace {

using nlohmann::json;
using List = std::vector<Scalar>;

bool Matches(const std::string& type, const std::string& conditional,
             json values, AttributeValue supplied) {
  StrategyAttribute attribute{conditional, "f", type, {}};
  if (values.is_array()) attribute.values = values.get<std::vector<json>>();
  RolloutStrategy strategy;
  strategy.id = "ormkorn";
  strategy.attributes = {attribute};
  return MatchStrategies({strategy}, "fv", {{"f", std::move(supplied)}},
                         std::chrono::system_clock::now())
      .has_value();
}

bool Matches(const std::string& type, const std::string& conditional,
             json values, Scalar supplied) {
  return Matches(type, conditional, std::move(values),
                 AttributeValue{false, {std::move(supplied)}});
}

std::string S(const char* text) { return text; }

// regex_vectors, all of them.
TEST(Strategies, RegexVectors) {
  struct Case {
    const char* pattern;
    const char* supplied;
    bool result;
  };
  for (const Case& c : std::vector<Case>{
           {R"(^[\w-\.]+$)", "kwong-pastry.co", true},
           {R"(^[\w-.]+$)", "kwong-pastry.co", true},
           {R"(^a\_b$)", "a_b", true},
           {R"(^a[^]b$)", "a\nb", true},
           {R"(^\s$)", "\xC2\xA0", true},
           {R"(^\s$)", "\xEF\xBB\xBF", true},
           {R"(^\s$)", "\xC2\x85", false},
           {R"(^a++$)", "aa", false},
           {R"(^a{2}+$)", "aa", false},
           {R"((?i)ling)", "LING", false},
           {R"([])", "a", false},
           {R"(^[^\S\n]$)", " ", true},
           {R"(^[^\S\n]$)", "\n", false},
           {R"(^\Z$)", "Z", true},
           {R"(^\a$)", "a", true},
           {R"(^\h$)", "h", true},
           {R"(^[\d-a-c]$)", "-", true},
           {R"(^[\d-a-c]$)", "b", false},
           {R"(^.$)", "\r", false},
           {R"(^.$)", "\xE2\x80\xA8", false},
           {R"(^\w$)", "\xC3\xA9", false},
           {R"(é\b)", "\xC3\xA9", false},
           {R"(^[a&&b]$)", "&", true},
           {R"(^a{,2}$)", "a{,2}", true},
           {R"(a(?<=a)?)", "a", false},
           {R"(a(?=b)?)", "a", true},
           {R"(^\p{L}$)", "p{L}", true},
           {R"(^\p{L}$)", "o", false},
           {R"(^\pL$)", "pL", true},
           {R"(^\p{2}$)", "pp", true},
           {R"(^[\p{L}]$)", "L", true},
           {R"(^[\p{L}]$)", "o", false},
           {R"(^\P{L}$)", "P{L}", true},
           {R"(^\P{L}$)", "1", false},
           {R"(^\k$)", "k", true},
           {R"(^\k<a>$)", "k<a>", true},
       }) {
    EXPECT_EQ(Matches("STRING", "REGEX", json::array({c.pattern}), S(c.supplied)),
              c.result)
        << c.pattern;
  }
}

// unicode_vectors: a composed é is not an e and an accent.
TEST(Strategies, UnicodeVectors) {
  const char* const composed = "\xC3\xA9";
  const std::string decomposed = "e\xCC\x81";
  EXPECT_FALSE(Matches("STRING", "EQUALS", {composed}, decomposed));
  EXPECT_TRUE(Matches("STRING", "NOT_EQUALS", {composed}, decomposed));
  EXPECT_FALSE(Matches("STRING", "ENDS_WITH", {composed}, "caf" + decomposed));
  EXPECT_TRUE(Matches("STRING", "STARTS_WITH", {"e"}, decomposed));
  EXPECT_TRUE(Matches("STRING", "INCLUDES", {"\xCC\x81"}, decomposed));
}

TEST(Strategies, DatesThatDoNotExist) {
  for (const char* const text :
       {"2020-13-45", "2020-00-10", "2020-02-30", "2021-02-29", "2020-04-31",
        "2020-02-30T10:00:00Z", "2021-05-05T24:00:00Z", "2021-05-05T10:60:00Z",
        "2021-05-05T23:59:60Z", "2021-05-05T10:00:00+24:00",
        "2021-05-05T10:00:00+05:75", "2021-05-05T10:00:00+99:99"}) {
    for (const char* const type : {"DATE", "DATETIME"}) {
      EXPECT_FALSE(Matches(type, "NOT_EQUALS", {"1999-01-01"}, S(text))) << text;
    }
  }
  for (const char* const text :
       {"2020-02-29", "2021-05-05T23:59:59Z", "2021-05-05T10:00:00+23:59"}) {
    EXPECT_TRUE(Matches("DATE", "NOT_EQUALS", {"1999-01-01"}, S(text))) << text;
  }
}

TEST(Strategies, DatesAreUtcWhateverTheTimeZone) {
  ::setenv("TZ", "Asia/Bangkok", 1);
  ::tzset();
  const json ten = {"2021-05-05T10:00:00Z"};
  EXPECT_TRUE(Matches("DATETIME", "EQUALS", ten, S("2021-05-05T10:00:00")));
  EXPECT_TRUE(Matches("DATETIME", "EQUALS", {"2021-05-05T10:00:00"},
                      S("2021-05-05T10:00:00Z")));
  EXPECT_TRUE(Matches("DATETIME", "GREATER", ten, S("2021-05-05T10:00:01.5")));
  EXPECT_TRUE(
      Matches("DATE", "EQUALS", {"2020-06-15"}, S("2020-06-15T23:30:00")));
  EXPECT_FALSE(Matches("DATETIME", "EQUALS", ten, S("2021-05-05 10:00:00Z")));
  EXPECT_FALSE(
      Matches("DATE", "EQUALS", {"2020-06-15"}, int64_t{1592179200000}));
  // A native date-time is its instant.
  const TimePoint time{std::chrono::seconds(1620208800)};
  EXPECT_TRUE(Matches("DATETIME", "EQUALS", ten,
                      time + std::chrono::milliseconds(999)));
  EXPECT_TRUE(Matches("DATE", "EQUALS", {"2021-05-05"}, time));
}

TEST(Strategies, Lists) {
  const auto list = [](List values) { return AttributeValue{true, values}; };
  EXPECT_FALSE(Matches("STRING", "EXCLUDES", {"tofu"}, list({"tofu", "uni"})));
  EXPECT_TRUE(Matches("STRING", "EXCLUDES", {"tofu"}, list({"chago", "uni"})));
  EXPECT_TRUE(Matches("STRING", "EQUALS", {"tofu"}, list({"uni", "tofu"})));
  EXPECT_FALSE(Matches("STRING", "EXCLUDES", {"tofu"}, list({})));
  EXPECT_FALSE(Matches("NUMBER", "NOT_EQUALS", {5}, list({"juad", int64_t{5}})));
  EXPECT_TRUE(Matches("NUMBER", "NOT_EQUALS", {5}, list({"juad", int64_t{6}})));
  EXPECT_FALSE(Matches("NUMBER", "NOT_EQUALS", {5}, list({"juad"})));
  EXPECT_FALSE(
      Matches("NUMBER", "EXCLUDES", {5}, list({int64_t{6}, int64_t{7}})));
  EXPECT_FALSE(Matches("BOOLEAN", "NOT_EQUALS", json::array(), list({false})));
  EXPECT_TRUE(Matches("IP_ADDRESS", "EXCLUDES", {"10.0.0.0/8"},
                      list({"::1", "192.168.1.1"})));
}

TEST(Strategies, UnknownTypesAndNullFieldsNeverFail) {
  EXPECT_FALSE(Matches("GEOFENCE", "NOT_EQUALS", {"isaan"}, S("kohn kaen")));
  EXPECT_FALSE(Matches("", "EQUALS", {"isaan"}, S("isaan")));
  const auto feature = FeatureState::FromJson(
      {{"id", "fv"},
       {"key", "ling"},
       {"version", 1},
       {"type", "STRING"},
       {"strategies",
        {{{"id", "a"}, {"attributes", nullptr}, {"percentage", nullptr}},
         {{"id", "b"},
          {"attributes",
           {{{"conditional", "NOT_EQUALS"},
             {"fieldName", "country"},
             {"type", "STRING"},
             {"values", nullptr}}}}},
         {{"id", "c"}, {"percentage", 1000000}, {"percentageAttributes", nullptr}}}}});
  ASSERT_TRUE(feature);
  const auto now = std::chrono::system_clock::now();
  const auto by_attribute = MatchStrategies(
      feature->strategies, "fv", {{"country", {false, {"thailand"}}}}, now);
  ASSERT_TRUE(by_attribute);
  EXPECT_EQ(by_attribute->strategy->id, "b");
  const auto by_percentage = MatchStrategies(feature->strategies, "fv",
                                             {{"userkey", {false, {"orm"}}}}, now);
  ASSERT_TRUE(by_percentage);
  EXPECT_EQ(by_percentage->strategy->id, "c");
}

// rollout-strategies.yaml mixed_regex_vectors, with the values in both orders.
TEST(Strategies, AnInvalidPatternAmongTheValues) {
  for (const char* const invalid : {"a++", "(", "[z-a]"}) {
    for (const json& values : {json::array({invalid, "^orm$"}),
                               json::array({"^orm$", invalid})}) {
      EXPECT_TRUE(Matches("STRING", "REGEX", values, std::string("orm")))
          << values;
      EXPECT_FALSE(Matches("STRING", "REGEX", values, std::string("ling")))
          << values;
    }
  }
}

// rollout-strategies.yaml mixed_ip_vectors, with the values in both orders.
TEST(Strategies, AnInvalidIpBlockAmongTheValues) {
  for (const char* const invalid : {"2001:db8::/32", "10.0.0.0/33", "kwong"}) {
    for (const json& values : {json::array({invalid, "10.0.0.0/8"}),
                               json::array({"10.0.0.0/8", invalid})}) {
      SCOPED_TRACE(values.dump());
      const auto matches = [&values](const char* conditional, const char* ip) {
        return Matches("IP_ADDRESS", conditional, values, std::string(ip));
      };
      EXPECT_TRUE(matches("EQUALS", "10.1.1.1"));
      EXPECT_TRUE(matches("INCLUDES", "10.1.1.1"));
      EXPECT_FALSE(matches("EQUALS", "8.8.8.8"));
      EXPECT_FALSE(matches("NOT_EQUALS", "8.8.8.8"));
      EXPECT_FALSE(matches("EXCLUDES", "8.8.8.8"));
    }
  }
}

// A malformed attribute must not be dropped, or the strategy would match more.
TEST(Strategies, MalformedAttributesDoNotMatch) {
  const auto feature = FeatureState::FromJson(
      {{"id", "fv"},
       {"key", "ling"},
       {"version", 1},
       {"type", "STRING"},
       {"strategies",
        {{{"id", "a"}, {"percentage", 1000000}, {"attributes", "fiona"}},
         {{"id", "b"}, {"percentage", 1000000}, {"attributes", {7}}}}}});
  ASSERT_TRUE(feature);
  EXPECT_FALSE(MatchStrategies(feature->strategies, "fv",
                               {{"userkey", {false, {"orm"}}}},
                               std::chrono::system_clock::now()));
}

}  // namespace
}  // namespace featurehub::internal
