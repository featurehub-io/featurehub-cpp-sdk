#include "featurehub/local_yaml.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <fstream>

#include "test/provider_util.h"

namespace featurehub::testing {
namespace {

using nlohmann::json;
using openfeature::Reason;

constexpr char kYaml[] = R"(
flagValues:
  kwong-pastry: mango
  keep-silent: true
  spoken: "TRUE"
  always-wonder: 42
  whole: 1.0
  fraction: 2.5
  quoted: "42"
  ling-orm: {shop: "omu&co", cats: [uni, 2]}
  chago: ~
)";

class LocalYamlTest : public ::testing::Test {
 protected:
  void Write(const std::string& text) { std::ofstream(file_) << text; }
  ~LocalYamlTest() override { std::filesystem::remove(file_); }

  LogHandler quiet_ = [](LogLevel, std::string_view) {};
  std::string file_ =
      ::testing::TempDir() + "featurehub-" +
      ::testing::UnitTest::GetInstance()->current_test_info()->name() + ".yaml";
};

TEST_F(LocalYamlTest, StoreAndInterceptorTogether) {
  Write(kYaml);
  ::setenv("FEATUREHUB_LOCAL_YAML", file_.c_str(), 1);
  LocalYamlValueInterceptor::Options watch;
  watch.watch_for_changes = true;
  watch.watch_interval = 1ms;
  ProviderOptions options;
  options.log = quiet_;
  options.stores = {std::make_shared<LocalYamlFeatureStore>()};
  options.interceptors = {std::make_shared<LocalYamlValueInterceptor>(watch)};
  const auto provider = Make(options);
  ASSERT_TRUE(provider->Init(User("ling")).ok());
  const auto user = User("ling");
  EXPECT_EQ(Read(*provider, "kwong-pastry", user), "mango");
  EXPECT_EQ(Read(*provider, "quoted", user), "42");
  EXPECT_TRUE((*provider->GetBooleanEvaluation("keep-silent", false, user))->GetValue());
  EXPECT_TRUE((*provider->GetBooleanEvaluation("spoken", false, user))->GetValue());
  EXPECT_EQ((*provider->GetIntegerEvaluation("always-wonder", 0, user))->GetValue(), 42);
  EXPECT_EQ((*provider->GetIntegerEvaluation("whole", 0, user))->GetValue(), 1);
  EXPECT_EQ((*provider->GetDoubleEvaluation("fraction", 0, user))->GetValue(), 2.5);
  const auto object =
      *provider->GetObjectEvaluation("ling-orm", openfeature::Value(), user);
  EXPECT_EQ(object->GetValue().AsStructure()->at("shop").AsString(), "omu&co");
  EXPECT_EQ((*provider->GetStringEvaluation("chago", "", user))->GetReason(),
            Reason::kDisabled);

  Write("flagValues: {kwong-pastry: durian and more, new-key: 1}");
  std::this_thread::sleep_for(5ms);
  EXPECT_EQ(Read(*provider, "kwong-pastry", user), "durian and more");
  EXPECT_EQ((*provider->GetIntegerEvaluation("new-key", 0, user))->GetErrorCode(),
            openfeature::ErrorCode::kFlagNotFound);
}

TEST_F(LocalYamlTest, StoreIds) {
  Write("flagValues: {my-feature: 1, alpha: 1, kwong-pastry: 1}");
  const auto repository = std::make_shared<FeatureRepository>();
  ASSERT_TRUE(LocalYamlFeatureStore(file_, quiet_).Attach({repository}).ok());
  // The ids are the vectors': a deletion by id finds each.
  std::vector<std::string> deleted;
  repository->AddFeaturesChangedListener(
      [&deleted](const auto& keys) { deleted.push_back(keys.at(0)); });
  for (const char* const id : {"fe6e9d24", "8ed3f6ad", "51a62218"}) {
    repository->NotifyDeleteFeature({{"id", id}});
  }
  EXPECT_EQ(deleted, (std::vector<std::string>{"my-feature", "alpha", "kwong-pastry"}));
}

TEST_F(LocalYamlTest, ConvertsToTheFeaturesType) {
  Write(kYaml);
  LocalYamlValueInterceptor::Options options;
  options.filename = file_;
  LocalYamlValueInterceptor interceptor(options);
  const auto as = [&](const char* key, FeatureType type) {
    FeatureState feature;
    feature.key = key;
    feature.type = type;
    return interceptor.Intercept(feature);
  };
  EXPECT_EQ(as("kwong-pastry", FeatureType::kBoolean), json(false));
  EXPECT_EQ(as("chago", FeatureType::kBoolean), json(false));
  EXPECT_EQ(as("quoted", FeatureType::kNumber), json(42.0));
  EXPECT_EQ(as("kwong-pastry", FeatureType::kNumber), json(nullptr));
  EXPECT_EQ(as("whole", FeatureType::kString), json("1"));
  EXPECT_EQ(as("ling-orm", FeatureType::kString), json(nullptr));
  EXPECT_EQ(as("always-wonder", FeatureType::kJson), json("42"));
  EXPECT_EQ(as("ling-orm", FeatureType::kJson),
            json(R"({"cats":["uni",2],"shop":"omu&co"})"));
  EXPECT_EQ(as("abu", FeatureType::kString), std::nullopt);
}

TEST_F(LocalYamlTest, BadFilesGiveNoValues) {
  for (const char* const text : {"flagValues: [", "other: 1", "- a", ""}) {
    Write(text);
    const auto repository = std::make_shared<FeatureRepository>();
    EXPECT_TRUE(LocalYamlFeatureStore(file_, quiet_).Attach({repository}).ok());
    EXPECT_EQ(repository->readiness(), Readiness::kNotReady) << text;
  }
  const auto repository = std::make_shared<FeatureRepository>();
  EXPECT_TRUE(LocalYamlFeatureStore("/no/such.yaml", quiet_).Attach({repository}).ok());
}

}  // namespace
}  // namespace featurehub::testing
