#include "featurehub/repository.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "src/repository_impl.h"
#include "test/test_server.h"

namespace featurehub {
namespace {

using ::testing::ElementsAre;
using ::testing::UnorderedElementsAre;
using nlohmann::json;
using featurehub::testing::Feature;

class RepositoryTest : public ::testing::Test {
 protected:
  RepositoryTest() {
    repository_.AddReadinessListener(
        [this](Readiness r) { readiness_.push_back(r); });
    repository_.AddFeaturesChangedListener(
        [this](const auto& keys) { changes_.push_back(keys); });
  }
  json Value(const std::string& key) {
    return repository_.impl().Evaluate(key, {}, {}).value;
  }
  bool Has(const std::string& key) {
    return repository_.impl().Evaluate(key, {}, {}).feature != nullptr;
  }
  void ChangeContext(const std::string& user) {
    repository_.impl().ChangeContext({{"userkey", {false, {user}}}});
  }

  FeatureRepository repository_;
  std::vector<Readiness> readiness_;
  std::vector<std::vector<std::string>> changes_;
};

TEST_F(RepositoryTest, ReadinessIsBroadcastOnlyWhenItChanges) {
  EXPECT_EQ(repository_.readiness(), Readiness::kNotReady);
  repository_.NotifyFeatures(json::array({Feature("1", "ling", 1, "STRING", "uni")}));
  repository_.NotifyFeatures(json::array({Feature("1", "ling", 2, "STRING", "tofu")}));
  EXPECT_THAT(readiness_, ElementsAre(Readiness::kReady));
  EXPECT_THAT(changes_, ElementsAre(ElementsAre("ling")));
  ChangeContext("orm");
  repository_.NotifyFeatures(json::array({Feature("1", "ling", 2, "STRING", "chago")}));
  EXPECT_THAT(readiness_, ElementsAre(Readiness::kReady, Readiness::kStale,
                                      Readiness::kReady));
  EXPECT_EQ(Value("ling"), "chago");  // the same version, another context
  EXPECT_EQ(changes_.size(), 1);
}

TEST_F(RepositoryTest, UpdateRule) {
  repository_.NotifyFeatures(json::array({Feature("1", "ling-orm", 7, "STRING", "new"),
                              Feature("2", "kwong", 1, "STRING", "pastry")}));
  // An older version of the same feature.
  repository_.NotifyFeatures(json::array({Feature("1", "ling-orm", 6, "STRING", "old")}));
  EXPECT_EQ(Value("ling-orm"), "new");
  EXPECT_FALSE(Has("kwong"));
  EXPECT_THAT(changes_, ElementsAre(ElementsAre("kwong")));
  // Another id is another feature, but only a full set from FeatureHub is sure
  // to be newer.
  repository_.NotifyFeature(Feature("2", "ling-orm", 1, "STRING", "again"));
  EXPECT_EQ(Value("ling-orm"), "new");
  repository_.NotifyFeatures(json::array({Feature("2", "ling-orm", 1, "STRING", "again")}),
                             FeatureSource::kStore);
  EXPECT_EQ(Value("ling-orm"), "new");
  repository_.NotifyFeatures(json::array({Feature("2", "ling-orm", 1, "STRING", "again")}));
  EXPECT_EQ(Value("ling-orm"), "again");
}

// One full set can hold a key twice, from two API keys' environments.
TEST_F(RepositoryTest, AKeyTwiceInOneFullSet) {
  const json high = Feature("1", "ling-orm", 7, "STRING", "high");
  const json low = Feature("2", "ling-orm", 1, "STRING", "low");
  for (const json& set : {json::array({high, low}), json::array({low, high})}) {
    repository_.NotifyFeatures(set);
    EXPECT_EQ(Value("ling-orm"), "high");
    repository_.NotifyFeatures(set);
    EXPECT_EQ(Value("ling-orm"), "high");
  }
  EXPECT_TRUE(changes_.empty());
  repository_.NotifyFeatures(
      json::array({high, Feature("3", "ling-orm", 7, "STRING", "last")}));
  EXPECT_EQ(Value("ling-orm"), "last");
}

TEST_F(RepositoryTest, WithoutAnIdOnlyTheVersionCounts) {
  json feature = Feature("1", "ling-orm", 7, "STRING", "new");
  repository_.NotifyFeatures(json::array({feature}));
  feature = Feature("", "ling-orm", 1, "STRING", "old");
  repository_.NotifyFeatures(json::array({feature}));
  EXPECT_EQ(Value("ling-orm"), "new");
}

TEST_F(RepositoryTest, UnknownTypesAndConditionalsKeepTheFeature) {
  for (const char* const field : {"type", "conditional"}) {
    for (const json& unknown : std::vector<json>{"GEOFENCE", nullptr, 28}) {
      json attribute = {{"type", "STRING"},
                        {"conditional", "NOT_EQUALS"},
                        {"fieldName", "userkey"},
                        {"values", json::array({"isaan"})}};
      attribute[field] = unknown;
      json feature = Feature("1", "ling", 1, "STRING", "plain");
      feature["strategies"] = json::array(
          {{{"id", "a"}, {"value", "no"}, {"attributes", json::array({attribute})}},
           {{"id", "b"}, {"value", "matched"}, {"percentage", 1000000}}});
      FeatureRepository repository;
      repository.NotifyFeatures(json::array({feature}));
      EXPECT_EQ(repository.impl()
                    .Evaluate("ling", {{"userkey", {false, {"orm"}}}}, {})
                    .value,
                "matched")
          << attribute;
    }
  }
}

TEST_F(RepositoryTest, InvalidPayloadsChangeNothing) {
  repository_.NotifyFeatures(json::array({Feature("1", "ling", 1, "STRING", "uni")}));
  for (const json& payload : std::vector<json>{"ling", {{"key", "ling"}}, 7,
                                               nullptr}) {
    EXPECT_EQ(repository_.NotifyFeatures(payload), NotifyResult::kInvalid);
  }
  EXPECT_EQ(Value("ling"), "uni");
  // Entries that are not features are skipped.
  json no_version = Feature("2", "orm", 1, "STRING", "x");
  no_version["version"] = nullptr;
  EXPECT_EQ(repository_.NotifyFeatures(
                json::array({Feature("1", "ling", 2, "STRING", "tofu"), no_version, "fiona"})),
            NotifyResult::kApplied);
  EXPECT_EQ(Value("ling"), "tofu");
  EXPECT_FALSE(Has("orm"));
}

TEST_F(RepositoryTest, ADeleteIsMatchedByIdIfBothHaveOne) {
  json without_id = Feature("", "orm", 1, "STRING", "a");
  without_id.erase("id");
  repository_.NotifyFeatures(
      json::array({Feature("2", "ling", 1, "STRING", "a"), without_id}));
  const auto held = [this](const char* key) {
    return repository_.impl().Evaluate(key, {}, {}).feature != nullptr;
  };
  repository_.NotifyDeleteFeature({{"key", "ling"}, {"id", "1"}});
  EXPECT_TRUE(held("ling"));  // made again since
  repository_.NotifyDeleteFeature({{"key", "ling"}, {"id", "2"}});
  EXPECT_FALSE(held("ling"));
  repository_.NotifyDeleteFeature({{"id", "9"}});
  EXPECT_TRUE(held("orm"));
  repository_.NotifyDeleteFeature({{"key", "orm"}, {"id", "9"}});
  EXPECT_FALSE(held("orm"));
}

TEST_F(RepositoryTest, SingleUpdatesAndDeletes) {
  repository_.NotifyFeatures(json::array({Feature("1", "ling", 1, "STRING", "uni")}));
  repository_.NotifyFeature(Feature("2", "orm", 1, "STRING", "tofu"));
  repository_.NotifyFeature(Feature("1", "ling", 1, "STRING", "uni"));
  EXPECT_EQ(Value("orm"), "tofu");
  // A late deletion of an earlier feature with the key.
  repository_.NotifyDeleteFeature({{"key", "orm"}, {"id", "0"}});
  EXPECT_TRUE(Has("orm"));
  repository_.NotifyDeleteFeature({{"key", "orm"}});
  repository_.NotifyDeleteFeature({{"id", "1"}});
  EXPECT_FALSE(Has("orm"));
  EXPECT_FALSE(Has("ling"));
  EXPECT_THAT(changes_, ElementsAre(ElementsAre("orm"), ElementsAre("orm"),
                                    ElementsAre("ling")));
  EXPECT_EQ(repository_.NotifyDeleteFeature("orm"), NotifyResult::kInvalid);
}

TEST_F(RepositoryTest, FailureBeforeFeaturesIsFinal) {
  repository_.NotifyBye();
  repository_.NotifyFailure("keep silent");
  repository_.NotifyFailure("again");
  EXPECT_EQ(repository_.readiness(), Readiness::kFailed);
  EXPECT_EQ(repository_.failure_message(), "keep silent");
  repository_.NotifyFeatures(json::array());
  EXPECT_THAT(readiness_, ElementsAre(Readiness::kFailed));
}

TEST_F(RepositoryTest, FailureDuringAContextChangeKeepsTheOldFeatures) {
  repository_.NotifyFeatures(json::array({Feature("1", "ling", 1, "STRING", "uni")}));
  ChangeContext("orm");
  repository_.NotifyFailure("rejected");
  EXPECT_THAT(readiness_, ElementsAre(Readiness::kReady, Readiness::kStale));
  EXPECT_TRUE(repository_.connection_failed());
  EXPECT_EQ(Value("ling"), "uni");
  EXPECT_FALSE(repository_.impl().HoldsCurrentContext());
  // A later full set is applied, but it stays stale.
  repository_.NotifyFeatures(json::array({Feature("1", "ling", 2, "STRING", "tofu")}));
  EXPECT_EQ(repository_.readiness(), Readiness::kStale);
  EXPECT_EQ(Value("ling"), "tofu");
}

TEST_F(RepositoryTest, ChangingBackToTheHeldContextAsItStops) {
  ChangeContext("ling");
  repository_.NotifyFeatures(json::array({Feature("1", "f", 1, "STRING", "uni")}));
  ChangeContext("orm");
  ChangeContext("ling");
  EXPECT_FALSE(repository_.impl().HoldsCurrentContext());
  repository_.NotifyFailure("rejected");
  EXPECT_TRUE(repository_.impl().HoldsCurrentContext());
  ChangeContext("orm");
  EXPECT_FALSE(repository_.impl().HoldsCurrentContext());
  ChangeContext("ling");
  EXPECT_TRUE(repository_.impl().HoldsCurrentContext());
}

TEST_F(RepositoryTest, IgnoresFeaturesForAnEarlierContext) {
  repository_.NotifyFeatures(json::array({Feature("1", "ling", 1, "STRING", "uni")}));
  const uint64_t earlier = repository_.CurrentContext().generation;
  ChangeContext("orm");
  EXPECT_EQ(repository_.NotifyFeatures(json::array(), FeatureSource::kFeatureHub,
                                       earlier),
            NotifyResult::kSuperseded);
  EXPECT_EQ(repository_.NotifyFeature(Feature("1", "ling", 2, "STRING", "x")),
            NotifyResult::kSuperseded);
  EXPECT_EQ(repository_.readiness(), Readiness::kStale);
  EXPECT_EQ(Value("ling"), "uni");
}

TEST_F(RepositoryTest, ConnectionEvents) {
  std::vector<std::string> log;
  repository_.AddReadinessListener(
      [&log](Readiness) { log.push_back("readiness"); });
  repository_.AddConnectionEventListener(
      [](ConnectionEvent) { throw std::runtime_error("kwong"); });
  repository_.AddConnectionEventListener([&log](ConnectionEvent e) {
    log.push_back(e == ConnectionEvent::kConnectionFailed ? "failed" : "stale");
  });
  repository_.NotifyFeatures(json::array());
  repository_.MarkEnvironmentStale();
  repository_.MarkEnvironmentStale();
  repository_.NotifyFailure("");
  EXPECT_THAT(log, ElementsAre("readiness", "readiness", "stale", "failed"));
  std::vector<ConnectionEvent> late;
  repository_.AddConnectionEventListener(
      [&late](ConnectionEvent e) { late.push_back(e); });
  EXPECT_THAT(late, ElementsAre(ConnectionEvent::kConnectionFailed,
                                ConnectionEvent::kEnvironmentStale));
}

}  // namespace
}  // namespace featurehub
