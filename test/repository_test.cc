#include "featurehub/repository.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <thread>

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
  // Always the same user, whose own attribute changes.
  bool HoldsCurrentContext() {
    return repository_.impl().Holds(repository_.CurrentContext().generation);
  }

  void ChangeContext(const std::string& snack) {
    repository_.impl().ChangeContext(
        {{"userkey", {false, {"ling"}}}, {"snack", {false, {snack}}}});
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
  ChangeContext("mango");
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

// featurehub-protocol.yaml conformance strategies-only-change.
TEST_F(RepositoryTest, StrategiesAloneAreAChange) {
  const auto with = [](const json& strategies) {
    json feature = Feature("1", "ling", 1, "STRING", "uni");
    feature["strategies"] = strategies;
    return feature;
  };
  const auto everyone = [](const char* value) {
    return json::array({{{"id", "s"}, {"value", value}, {"percentage", 1000000}}});
  };
  const auto value = [this] {
    return repository_.impl()
        .Evaluate("ling", {{"userkey", {false, {"orm"}}}}, {})
        .value;
  };
  for (const auto source : {FeatureSource::kStore, FeatureSource::kFeatureHub}) {
    changes_.clear();
    repository_.NotifyFeatures(json::array({with(everyone("tofu"))}), source);
    EXPECT_EQ(value(), "tofu");
    changes_.clear();
    repository_.NotifyFeatures(json::array({with(everyone("chago"))}), source);
    EXPECT_EQ(value(), "chago");
    EXPECT_THAT(changes_, ElementsAre(ElementsAre("ling")));
    repository_.NotifyFeatures(json::array({with(everyone("chago"))}), source);
    EXPECT_EQ(changes_.size(), 1);
    repository_.NotifyFeature(with(everyone("char-siu")));
    EXPECT_EQ(value(), "char-siu");
    repository_.NotifyFeature(with(everyone("char-siu")));
    EXPECT_THAT(changes_, ElementsAre(ElementsAre("ling"), ElementsAre("ling")));
  }
  // Each part of a strategy counts.
  json strategy = {{"id", "s"},
                   {"value", 1},
                   {"percentage", 5},
                   {"percentageAttributes", {"userkey"}},
                   {"attributes",
                    {{{"conditional", "EQUALS"},
                      {"fieldName", "country"},
                      {"type", "STRING"},
                      {"values", {"thailand"}}}}}};
  repository_.NotifyFeature(with(json::array({strategy})));
  const json other = {{"/0/id", "t"},
                      {"/0/value", 2},
                      {"/0/percentage", 6},
                      {"/0/percentageAttributes/0", "session"},
                      {"/0/attributes/0/conditional", "NOT_EQUALS"},
                      {"/0/attributes/0/fieldName", "device"},
                      {"/0/attributes/0/type", "BOOLEAN"},
                      {"/0/attributes/0/values/0", "isaan"}};
  json strategies = json::array({strategy});
  for (const auto& [path, changed] : other.items()) {
    changes_.clear();
    strategies[json::json_pointer(path)] = changed;
    repository_.NotifyFeature(with(strategies));
    EXPECT_EQ(changes_.size(), 1) << path;
  }
  // None, however it is written.
  repository_.NotifyFeature(with(nullptr));
  changes_.clear();
  repository_.NotifyFeature(with(json::array()));
  repository_.NotifyFeature(Feature("1", "ling", 1, "STRING", "uni"));
  EXPECT_TRUE(changes_.empty());
}

// Conformance id-only-change: a percentage is worked out from the id.
TEST_F(RepositoryTest, TheIdAloneIsAChange) {
  const auto with = [](const std::string& id) {
    json feature = Feature(id, "ling-orm", 1, "STRING", "uni");
    feature["strategies"] =
        json::array({{{"id", "s"}, {"value", "tofu"}, {"percentage", 500000}}});
    return json::array({feature});
  };
  const auto value = [this] {
    return repository_.impl()
        .Evaluate("ling-orm", {{"userkey", {false, {"orm"}}}}, {})
        .value;
  };
  repository_.NotifyFeatures(with("1"));
  const json before = value();
  int id = 2;
  do {
    ASSERT_LT(id, 50);
    changes_.clear();
    repository_.NotifyFeatures(with(std::to_string(id++)));
    ASSERT_THAT(changes_, ElementsAre(ElementsAre("ling-orm")));
  } while (value() == before);
}

// Conformance renamed-feature.
TEST_F(RepositoryTest, ARenamedFeature) {
  // FeatureHub gives a renamed feature no new version.
  for (const json& renamed : {Feature("1", "new", 2, "STRING", "tofu"),
                              Feature("1", "new", 1, "STRING", "uni")}) {
    for (const bool full_set : {true, false}) {
      for (const char* const deleted : {"old", "new"}) {
        repository_.NotifyFeatures(
            json::array({Feature("1", "old", 1, "STRING", "uni")}));
        changes_.clear();
        full_set ? repository_.NotifyFeatures(json::array({renamed}))
                 : repository_.NotifyFeature(renamed);
        EXPECT_FALSE(Has("old"));
        EXPECT_EQ(Value("new"), renamed["value"]);
        ASSERT_EQ(changes_.size(), 1);
        EXPECT_THAT(changes_[0], UnorderedElementsAre("old", "new"));
        repository_.NotifyDeleteFeature({{"id", "1"}, {"key", deleted}});
        EXPECT_FALSE(Has("old"));
        EXPECT_FALSE(Has("new"));
        EXPECT_EQ(changes_.size(), 2);
      }
    }
  }
}

// Conformance renamed-feature-late-update.
TEST_F(RepositoryTest, ALateUpdateFromBeforeARename) {
  const json late = Feature("1", "old", 1, "STRING", "uni");
  repository_.NotifyFeatures(json::array({Feature("1", "new", 2, "STRING", "tofu")}));
  repository_.NotifyFeature(late);
  repository_.NotifyFeatures(json::array({late}), FeatureSource::kStore);
  EXPECT_FALSE(Has("old"));
  EXPECT_EQ(Value("new"), "tofu");
  EXPECT_TRUE(changes_.empty());
}

// Conformance renamed-feature-store.
TEST_F(RepositoryTest, AStoreDoesNotUndoARename) {
  const json renamed = Feature("1", "new", 1, "STRING", "tofu");
  const json old = Feature("1", "old", 1, "STRING", "tofu");
  repository_.NotifyFeatures(json::array({old}), FeatureSource::kStore);
  repository_.NotifyFeatures(json::array({renamed}));
  EXPECT_EQ(Value("new"), "tofu");
  EXPECT_TRUE(Value("old").is_null());
  std::atomic<int> changes{0};
  repository_.AddFeaturesChangedListener([&](const auto&) { ++changes; });
  // Alone, and with a deleted feature that had the new key before.
  for (const json& stored :
       {json::array({old}),
        json::array({old, Feature("2", "new", 1, "STRING", "juad")}),
        json::array({old, Feature("2", "new", 5, "STRING", "juad")}),
        json::array({Feature("2", "new", 5, "STRING", "juad"), old}),
        json::array({Feature("1", "new", 1, "NUMBER", 7)})}) {
    repository_.NotifyFeatures(stored, FeatureSource::kStore);
    EXPECT_EQ(Value("new"), "tofu") << stored;
    EXPECT_TRUE(Value("old").is_null()) << stored;
  }
  EXPECT_EQ(changes, 0);
  repository_.NotifyFeatures(
      json::array({Feature("1", "newer", 2, "STRING", "uni")}),
      FeatureSource::kStore);
  EXPECT_EQ(Value("newer"), "uni");
  EXPECT_TRUE(Value("new").is_null());
}

// The store's copy is from before the rename though it is older too.
TEST_F(RepositoryTest, AStoresOlderCopyDoesNotUndoARename) {
  repository_.NotifyFeatures(
      json::array({Feature("1", "new", 2, "STRING", "tofu")}));
  const json old = Feature("1", "old", 1, "STRING", "uni");
  const json other = Feature("2", "new", 5, "STRING", "juad");
  for (const json& stored : {json::array({old, other}),
                             json::array({other, old})}) {
    repository_.NotifyFeatures(stored, FeatureSource::kStore);
    EXPECT_EQ(Value("new"), "tofu") << stored;
    EXPECT_FALSE(Has("old")) << stored;
  }
  EXPECT_TRUE(changes_.empty());
}

// One of them is out of date, whichever is last.
TEST_F(RepositoryTest, AStoresKeyHeldTwice) {
  const json newer = Feature("1", "b", 2, "STRING", "uni");
  const json old = Feature("2", "b", 1, "STRING", "juad");
  for (const json& stored : {json::array({newer, old}),
                             json::array({old, newer})}) {
    SCOPED_TRACE(stored);
    FeatureRepository repository;
    repository.NotifyFeatures(
        json::array({Feature("1", "b", 1, "STRING", "tofu"),
                     Feature("2", "c", 1, "STRING", "pastry")}));
    repository.NotifyFeatures(stored, FeatureSource::kStore);
    const auto value = [&](const char* key) {
      return repository.impl().Evaluate(key, {}, {}).value;
    };
    EXPECT_EQ(value("b"), "uni");
    EXPECT_EQ(value("c"), "pastry");
    EXPECT_EQ(repository.impl().IdsAndVersions().size(), 2);
  }
}

// Conformance renamed-feature-store: a feature whose key a kept one has is
// ignored, but it is in the store's set, so a copy held under another key stays.
TEST_F(RepositoryTest, AnIgnoredFeatureOfAStoresIsNotRemoved) {
  const json old = Feature("1", "uni", 1, "STRING", "uni");
  const json moved = Feature("2", "chago", 2, "STRING", "fiona");
  const json third = Feature("3", "chago", 1, "STRING", "tofu");
  for (const json& stored :
       {json::array({old, moved}), json::array({moved, old}),
        json::array({old, moved, third}), json::array({third, old, moved})}) {
    SCOPED_TRACE(stored);
    FeatureRepository repository;
    repository.NotifyFeatures(
        json::array({Feature("1", "chago", 2, "STRING", "ling"),
                     Feature("2", "juad", 1, "STRING", "orm")}));
    repository.NotifyFeatures(stored, FeatureSource::kStore);
    const auto value = [&](const char* key) {
      return repository.impl().Evaluate(key, {}, {}).value;
    };
    EXPECT_EQ(value("chago"), "ling");
    EXPECT_EQ(value("juad"), "orm");
    EXPECT_EQ(repository.impl().IdsAndVersions().size(), 2);
  }
}

// Two others of the store's have the kept one's key, in every order.
TEST_F(RepositoryTest, EveryIgnoredFeatureOfAStoresIsInItsSet) {
  for (const int version : {1, 2}) {
    std::vector<json> stored{Feature("1", "uni", 1, "STRING", "uni"),
                             Feature("2", "chago", 2, "STRING", "fiona"),
                             Feature("3", "chago", version, "STRING", "tofu")};
    std::sort(stored.begin(), stored.end());
    do {
      SCOPED_TRACE(json(stored));
      FeatureRepository repository;
      repository.NotifyFeatures(
          json::array({Feature("1", "chago", 2, "STRING", "ling"),
                       Feature("2", "juad", 1, "STRING", "orm"),
                       Feature("3", "pastry", 1, "STRING", "kwong")}));
      repository.NotifyFeatures(json(stored), FeatureSource::kStore);
      const auto value = [&](const char* key) {
        return repository.impl().Evaluate(key, {}, {}).value;
      };
      EXPECT_EQ(value("chago"), "ling");
      EXPECT_EQ(value("juad"), "orm");
      EXPECT_EQ(value("pastry"), "kwong");
      EXPECT_EQ(repository.impl().IdsAndVersions().size(), 3);
    } while (std::next_permutation(stored.begin(), stored.end()));
  }
}

// With nothing to show which is out of date, the last is taken.
TEST_F(RepositoryTest, AStoresKeyHeldTwiceWithNothingElseKnown) {
  repository_.NotifyFeatures(
      json::array({Feature("1", "kwong", 5, "STRING", "uni"),
                   Feature("2", "kwong", 1, "STRING", "tofu")}),
      FeatureSource::kStore);
  EXPECT_EQ(Value("kwong"), "tofu");
}

// Every set that a store can have from before some of the features held were
// renamed or changed: none of them changes anything.
TEST_F(RepositoryTest, NoOldSetOfAStoresChangesAnything) {
  const std::vector<std::string> keys{"a", "b", "c", "d"};
  for (const std::vector<int>& versions :
       {std::vector<int>{1, 1, 1}, {2, 2, 2}, {1, 2, 3}, {3, 1, 2}}) {
    json held = json::array();
    for (int i = 0; i < 3; ++i) {
      held.push_back(Feature(std::to_string(i), keys[i], versions[i], "STRING",
                             "held" + std::to_string(i)));
    }
    FeatureRepository repository;
    repository.NotifyFeatures(held);
    int changes = 0;
    repository.AddFeaturesChangedListener([&](const auto&) { ++changes; });
    const auto now = [&] {
      std::string all;
      for (const std::string& key : keys) {
        all += repository.impl().Evaluate(key, {}, {}).value.dump() + " ";
      }
      return all;
    };
    const std::string before = now();
    int tried = 0;
    for (int arrangement = 0; arrangement < 64; ++arrangement) {
      const int key_of[] = {arrangement % 4, arrangement / 4 % 4,
                            arrangement / 16};
      for (int a = 1; a <= versions[0]; ++a) {
        for (int b = 1; b <= versions[1]; ++b) {
          for (int c = 1; c <= versions[2]; ++c) {
            const int version_of[] = {a, b, c};
            std::vector<int> order{0, 1, 2};
            do {
              json stored = json::array();
              for (const int i : order) {
                // The copy at the version and key held is the one held.
                stored.push_back(
                    key_of[i] == i
                        ? held[i]
                        : Feature(std::to_string(i), keys[key_of[i]],
                                  version_of[i], "STRING", "old"));
              }
              ++tried;
              repository.NotifyFeatures(stored, FeatureSource::kStore);
              ASSERT_EQ(now(), before) << stored;
              ASSERT_EQ(changes, 0) << stored;
            } while (std::next_permutation(order.begin(), order.end()));
          }
        }
      }
    }
    EXPECT_GE(tried, 64 * 6);
  }
}

// The store has the feature held, and one made again with its key.
TEST_F(RepositoryTest, AStoresFeatureMadeAgainWithTheKey) {
  for (const char* const type : {"STRING", "JSON"}) {
    FeatureRepository repository;
    repository.NotifyFeatures(
        json::array({Feature("1", "kwong", 1, "STRING", "tofu")}));
    repository.NotifyFeatures(
        json::array({Feature("1", "kwong", 1, type, "tofu"),
                     Feature("2", "kwong", 2, "STRING", "uni")}),
        FeatureSource::kStore);
    EXPECT_EQ(repository.impl().Evaluate("kwong", {}, {}).value, "uni") << type;
  }
}

// It is FeatureHub's set for the current context that counts.
TEST_F(RepositoryTest, AStoresRenameAfterAContextChange) {
  ChangeContext("char-siu");
  repository_.NotifyFeatures(
      json::array({Feature("1", "new", 1, "STRING", "tofu")}));
  ChangeContext("mango");
  repository_.NotifyFeatures(
      json::array({Feature("1", "old", 1, "STRING", "uni")}),
      FeatureSource::kStore);
  EXPECT_EQ(Value("old"), "uni");
  EXPECT_TRUE(Value("new").is_null());
}

// Conformance new-context-older-version.
TEST_F(RepositoryTest, ANewContextsFullSetReplacesWhateverTheVersions) {
  for (const FeatureSource source :
       {FeatureSource::kFeatureHub, FeatureSource::kStore}) {
    ChangeContext("char-siu");
    repository_.NotifyFeatures(
        json::array({Feature("1", "kwong", 9, "STRING", "char-siu")}));
    ChangeContext("mango");
    repository_.NotifyFeatures(
        json::array({Feature("1", "kwong", 4, "STRING", "mango")}), source);
    EXPECT_EQ(Value("kwong"), "mango");
    repository_.NotifyFeatures(
        json::array({Feature("1", "kwong", 3, "STRING", "juad")}), source);
    EXPECT_EQ(Value("kwong"), "mango");
  }
}

// One that came before any full set was the earlier context's too.
TEST_F(RepositoryTest, ASingleFeatureOfAnEarlierContextIsForgotten) {
  ChangeContext("char-siu");
  repository_.NotifyFeature(Feature("1", "kwong", 9, "STRING", "char-siu"));
  ChangeContext("mango");
  repository_.NotifyFeatures(
      json::array({Feature("1", "kwong", 4, "STRING", "mango")}));
  EXPECT_EQ(Value("kwong"), "mango");
}

// Conformance context-changed-by-a-listener.
TEST_F(RepositoryTest, AListenerThatChangesTheContext) {
  for (const bool readiness : {true, false}) {
    FeatureRepository repository;
    const auto change = [&repository](const std::string& snack) {
      return repository.impl().ChangeContext(
          {{"userkey", {false, {"ling"}}}, {"snack", {false, {snack}}}});
    };
    change("char-siu");
    if (readiness) {
      repository.AddReadinessListener([&](Readiness) { change("mango"); });
    } else {
      repository.NotifyFeatures(
          json::array({Feature("1", "kwong", 1, "STRING", "first")}));
      repository.AddFeaturesChangedListener([&](const auto&) { change("mango"); });
    }
    repository.NotifyFeatures(
        json::array({Feature("1", "kwong", 9, "STRING", "char-siu")}));
    EXPECT_EQ(repository.readiness(), Readiness::kStale);
    EXPECT_FALSE(repository.impl().WaitForFeatures(
        std::chrono::steady_clock::now() + std::chrono::milliseconds(20)));
    repository.NotifyFeatures(
        json::array({Feature("1", "kwong", 2, "STRING", "mango")}));
    EXPECT_EQ(repository.readiness(), Readiness::kReady);
    EXPECT_EQ(repository.impl().Evaluate("kwong", {}, {}).value, "mango");
  }
}

// transport.context_of_features.changed_back: each change counts on its own.
TEST_F(RepositoryTest, AContextChangedAndChangedBack) {
  ChangeContext("char-siu");
  const uint64_t first = repository_.CurrentContext().generation;
  ChangeContext("mango");
  ChangeContext("char-siu");
  EXPECT_EQ(repository_.NotifyFeatures(
                json::array({Feature("1", "kwong", 1, "STRING", "late")}),
                FeatureSource::kFeatureHub, first),
            NotifyResult::kSuperseded);
  EXPECT_EQ(repository_.readiness(), Readiness::kNotReady);
}

// renamed_feature.versions and swapped_keys.
TEST_F(RepositoryTest, SwappedKeys) {
  const auto pair = [](int one, int two, bool swapped) {
    return json::array({Feature("1", swapped ? "b" : "a", one, "STRING", "ling"),
                        Feature("2", swapped ? "a" : "b", two, "STRING", "orm")});
  };
  const auto expect = [](FeatureRepository& r, const char* a, const char* b) {
    EXPECT_EQ(r.impl().Evaluate("a", {}, {}).value, a);
    EXPECT_EQ(r.impl().Evaluate("b", {}, {}).value, b);
  };
  {
    // FeatureHub's set says which key each has, whatever the versions.
    FeatureRepository repository;
    repository.NotifyFeatures(pair(5, 5, false));
    repository.NotifyFeatures(pair(1, 7, true));
    expect(repository, "orm", "ling");
  }
  for (const bool reversed : {false, true}) {
    const auto stored = [&](int one, int two) {
      json set = pair(one, two, true);
      if (reversed) std::reverse(set.begin(), set.end());
      return set;
    };
    FeatureRepository repository;
    repository.NotifyFeatures(pair(1, 5, false), FeatureSource::kStore);
    // A lower version is rejected, and then the other has no key to go to.
    repository.NotifyFeatures(stored(2, 4), FeatureSource::kStore);
    expect(repository, "ling", "orm");
    // Each frees the other's key, though 2 is lower than the 5 that has it.
    repository.NotifyFeatures(stored(2, 6), FeatureSource::kStore);
    expect(repository, "orm", "ling");
  }
}

// Conformance version-not-a-number.
TEST_F(RepositoryTest, AVersionThatIsNotANumber) {
  for (const FeatureSource source :
       {FeatureSource::kFeatureHub, FeatureSource::kStore}) {
    for (const json& version : {json("kwong"), json("5"), json(nullptr)}) {
      FeatureRepository repository;
      json orm = Feature("2", "orm", 1, "STRING", "uni");
      orm["version"] = version;
      repository.NotifyFeatures(
          json::array({Feature("1", "ling", 2, "STRING", "tofu"), orm}), source);
      EXPECT_EQ(repository.impl().Evaluate("ling", {}, {}).value, "tofu");
      EXPECT_EQ(repository.NotifyFeature(orm), NotifyResult::kInvalid);
      EXPECT_EQ(repository.impl().Evaluate("orm", {}, {}).feature, nullptr);
    }
  }
}

// A store renames one feature, and has an old copy of another under the key that
// leaves free.
TEST_F(RepositoryTest, AStoresRenameWithAnOldCopyUnderTheOldKey) {
  for (const int old_version : {1, 3}) {
    SCOPED_TRACE(old_version);
    FeatureRepository repository;
    repository.NotifyFeatures(
        json::array({Feature("1", "kwong", 1, "STRING", "pastry"),
                     Feature("2", "tofu", 5, "STRING", "char-siu")}));
    repository.NotifyFeatures(
        json::array({Feature("1", "kwong-pastry", 2, "STRING", "juad"),
                     Feature("2", "kwong", old_version, "STRING", "uni")}),
        FeatureSource::kStore);
    const auto read = [&repository](const char* key) {
      return repository.impl().Evaluate(key, {}, {});
    };
    EXPECT_EQ(read("kwong-pastry").value, "juad");
    EXPECT_EQ(read("tofu").value, "char-siu");
    EXPECT_EQ(read("kwong").feature, nullptr);
  }
}

TEST_F(RepositoryTest, RenamedToAKeyInUse) {
  const json held = json::array({Feature("1", "old", 1, "STRING", "uni"),
                                 Feature("2", "new", 5, "STRING", "chago")});
  repository_.NotifyFeatures(held);
  // It is refused by the feature with the key, so neither changes.
  repository_.NotifyFeature(Feature("1", "new", 2, "STRING", "tofu"));
  EXPECT_EQ(Value("old"), "uni");
  EXPECT_EQ(Value("new"), "chago");
  repository_.NotifyFeatures(json::array({Feature("1", "new", 2, "STRING", "tofu")}),
                             FeatureSource::kStore);
  EXPECT_EQ(Value("old"), "uni");
  EXPECT_EQ(Value("new"), "chago");
  EXPECT_TRUE(changes_.empty());
  repository_.NotifyFeature(Feature("1", "new", 6, "STRING", "tofu"));
  EXPECT_FALSE(Has("old"));
  EXPECT_EQ(Value("new"), "tofu");
  // Two features that swap their keys, in one set.
  for (const auto source : {FeatureSource::kFeatureHub, FeatureSource::kStore}) {
    FeatureRepository swapped;
    const auto value = [&swapped](const char* key) {
      return swapped.impl().Evaluate(key, {}, {}).value;
    };
    swapped.NotifyFeatures(held);
    swapped.NotifyFeatures(json::array({Feature("1", "new", 6, "STRING", "uni"),
                                        Feature("2", "old", 6, "STRING", "chago")}),
                           source);
    EXPECT_EQ(value("new"), "uni");
    EXPECT_EQ(value("old"), "chago");
  }
}

// Conformance late-delete, for one the repository itself held before.
TEST_F(RepositoryTest, ALateDeleteOfAFeatureMadeAgain) {
  const json first = Feature("1", "ling-orm", 1, "STRING", "uni");
  const json second = Feature("2", "ling-orm", 1, "STRING", "tofu");
  for (int how = 0; how < 3; ++how) {
    repository_.NotifyFeatures(json::array({first}));
    if (how == 0) repository_.NotifyDeleteFeature({{"id", "1"}});
    if (how == 1) repository_.NotifyFeatures(json::array());
    repository_.NotifyFeatures(json::array({second}));
    repository_.NotifyDeleteFeature({{"id", "1"}, {"key", "ling-orm"}});
    repository_.NotifyDeleteFeature({{"id", "1"}});
    EXPECT_EQ(Value("ling-orm"), "tofu") << how;
  }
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
  ChangeContext("mango");
  repository_.NotifyFailure("rejected");
  EXPECT_THAT(readiness_, ElementsAre(Readiness::kReady, Readiness::kStale));
  EXPECT_TRUE(repository_.connection_failed());
  EXPECT_EQ(Value("ling"), "uni");
  EXPECT_FALSE(HoldsCurrentContext());
  // A later full set is applied, but it stays stale.
  repository_.NotifyFeatures(json::array({Feature("1", "ling", 2, "STRING", "tofu")}));
  EXPECT_EQ(repository_.readiness(), Readiness::kStale);
  EXPECT_EQ(Value("ling"), "tofu");
}

TEST_F(RepositoryTest, ChangingBackToTheHeldContextAsItStops) {
  ChangeContext("char-siu");
  repository_.NotifyFeatures(json::array({Feature("1", "f", 1, "STRING", "uni")}));
  ChangeContext("mango");
  ChangeContext("char-siu");
  EXPECT_FALSE(HoldsCurrentContext());
  repository_.NotifyFailure("rejected");
  EXPECT_TRUE(HoldsCurrentContext());
  ChangeContext("mango");
  EXPECT_FALSE(HoldsCurrentContext());
  ChangeContext("char-siu");
  EXPECT_TRUE(HoldsCurrentContext());
}

TEST_F(RepositoryTest, IgnoresFeaturesForAnEarlierContext) {
  repository_.NotifyFeatures(json::array({Feature("1", "ling", 1, "STRING", "uni")}));
  const uint64_t earlier = repository_.CurrentContext().generation;
  ChangeContext("mango");
  EXPECT_EQ(repository_.NotifyFeatures(json::array(), FeatureSource::kFeatureHub,
                                       earlier),
            NotifyResult::kSuperseded);
  EXPECT_EQ(repository_.NotifyFeature(Feature("1", "ling", 2, "STRING", "x")),
            NotifyResult::kSuperseded);
  EXPECT_EQ(repository_.readiness(), Readiness::kStale);
  EXPECT_EQ(Value("ling"), "uni");
}

// Conformance transport-late-features.
TEST_F(RepositoryTest, IgnoresHowAnEarlierContextsRequestEnded) {
  ChangeContext("char-siu");
  const uint64_t before = repository_.CurrentContext().generation;
  ChangeContext("mango");
  const uint64_t after = repository_.CurrentContext().generation;
  EXPECT_EQ(repository_.NotifyBye(before), NotifyResult::kSuperseded);
  EXPECT_EQ(repository_.NotifyFailure("rejected", before), NotifyResult::kSuperseded);
  EXPECT_EQ(repository_.MarkEnvironmentStale(before), NotifyResult::kSuperseded);
  EXPECT_FALSE(repository_.connection_failed());
  EXPECT_FALSE(repository_.environment_stale());
  EXPECT_EQ(repository_.failure_message(), "");
  EXPECT_TRUE(readiness_.empty());
  repository_.NotifyFeatures(json::array({Feature("1", "who", 1, "STRING", "mango")}),
                             FeatureSource::kFeatureHub, after);
  EXPECT_EQ(Value("who"), "mango");
  EXPECT_EQ(repository_.NotifyBye(after), NotifyResult::kApplied);
  EXPECT_EQ(repository_.MarkEnvironmentStale(after), NotifyResult::kApplied);
  EXPECT_EQ(repository_.NotifyFailure("rejected", after), NotifyResult::kApplied);
  EXPECT_TRUE(repository_.connection_failed());
  EXPECT_TRUE(repository_.environment_stale());
}

TEST(Repository, LateFeaturesWhileTheContextChanges) {
  FeatureRepository repository;
  std::atomic<bool> done{false};
  std::vector<std::thread> sources;
  for (int i = 0; i < 4; ++i) {
    sources.emplace_back([&] {
      while (!done) {
        const SourceContext context = repository.CurrentContext();
        std::this_thread::yield();
        repository.NotifyFeatures(
            json::array({Feature("1", "who", 1, "STRING", context.header)}),
            FeatureSource::kFeatureHub, context.generation);
        repository.NotifyFeature(Feature("1", "who", 1, "STRING", context.header),
                                 context.generation);
      }
    });
  }
  for (int i = 0; i < 1000; ++i) {
    const std::string snack = "mango" + std::to_string(i);
    repository.impl().ChangeContext(
        {{"userkey", {false, {"ling"}}}, {"snack", {false, {snack}}}});
    ASSERT_TRUE(repository.impl().WaitForFeatures(
        std::chrono::steady_clock::now() + std::chrono::seconds(10)));
    ASSERT_EQ(repository.impl().Evaluate("who", {}, {}).value, "snack=" + snack + ",userkey=ling");
  }
  done = true;
  for (std::thread& source : sources) source.join();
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

// Conformance listeners-still-true.
TEST(Repository, AReadinessListenerIsNotToldAnEarlierValue) {
  FeatureRepository repository;
  std::vector<Readiness> first, second;
  repository.AddReadinessListener([&](Readiness readiness) {
    first.push_back(readiness);
    if (readiness == Readiness::kReady) repository.NotifyFailure("rejected");
  });
  repository.AddReadinessListener(
      [&](Readiness readiness) { second.push_back(readiness); });
  repository.NotifyFeatures(nlohmann::json::array());
  EXPECT_THAT(first, ElementsAre(Readiness::kReady, Readiness::kStale));
  EXPECT_THAT(second, ElementsAre(Readiness::kStale));
}

}  // namespace
}  // namespace featurehub
