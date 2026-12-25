#include "featurehub/feature_updater.h"

#include <gtest/gtest.h>

#include "test/test_server.h"

namespace featurehub::testing {
namespace {

using nlohmann::json;

FeatureUpdater Updater(const TestServer& server) {
  FeatureUpdaterOptions options;
  options.edge_url = server.url() + "/?tier=a";
  options.api_key = "default/isaan/ling*orm";
  options.headers = {{"x-gateway", "omu"}, {"X-Featurehub", "evil"}};
  return *FeatureUpdater::Create(options);
}

TEST(FeatureUpdater, Requests) {
  TestServer server([](const Request&, int, TestServer::Reply& r) { r.Send(200); });
  const FeatureUpdater updater = Updater(server);
  updater.Update("kwong pastry", {json("mango"), false, false});
  updater.Update("f", {json({{"shop", "omu&co"}})});
  updater.Update("f", {std::nullopt, true, false});
  updater.Update("f", {std::nullopt, false, true});
  const auto requests = server.requests();
  ASSERT_EQ(requests.size(), 4);
  EXPECT_EQ(requests[0].method, "PUT");
  EXPECT_EQ(requests[0].target,
            "/features/default/isaan/ling*orm/kwong%20pastry?tier=a");
  EXPECT_EQ(requests[0].Header("content-type"), "application/json");
  EXPECT_EQ(requests[0].Header("x-gateway"), "omu");
  EXPECT_FALSE(requests[0].Has("x-featurehub"));
  EXPECT_EQ(json::parse(requests[0].body), json({{"value", "mango"}, {"lock", false}}));
  EXPECT_EQ(json::parse(requests[1].body),
            json({{"value", R"({"shop":"omu&co"})"}}));
  EXPECT_EQ(json::parse(requests[2].body),
            json({{"updateValue", true}, {"lock", false}}));
  EXPECT_EQ(json::parse(requests[3].body), json({{"lock", true}}));
}

TEST(FeatureUpdater, AnEdgeUrlWithAQuery) {
  TestServer server([](const Request&, int, TestServer::Reply& r) { r.Send(200); });
  for (const char* const path : {"/edge?", "/edge/?"}) {
    FeatureUpdaterOptions options;
    options.edge_url = server.url() + path + "tenant=omu%26co&sdk_version=1&b=tofu";
    options.api_key = "default/isaan/ling*orm";
    options.headers = {{"x-gateway", "omu"}};
    const auto updater = FeatureUpdater::Create(options);
    ASSERT_TRUE(updater.ok());
    EXPECT_TRUE(updater->Update("omu&co/char-siu?#ลิง", {json(true)}).success());
    const Request request = server.requests().back();
    EXPECT_EQ(request.target,
              "/edge/features/default/isaan/ling*orm/"
              "omu%26co%2Fchar-siu%3F%23%E0%B8%A5%E0%B8%B4%E0%B8%87"
              "?tenant=omu%26co&b=tofu");
    EXPECT_EQ(request.Header("x-gateway"), "omu");
  }
}

TEST(FeatureUpdater, TheEdgeUrlsEscapesAreSentAsTheyAre) {
  TestServer server([](const Request&, int, TestServer::Reply& r) { r.Send(200); });
  FeatureUpdaterOptions options;
  options.edge_url = server.url() + "/edge/?" + kEscapes;
  options.api_key = "default/isaan/ling*orm";
  const auto updater = FeatureUpdater::Create(options);
  ASSERT_TRUE(updater.ok());
  updater->Update("ling", {json(true)});
  EXPECT_EQ(server.requests().at(0).target,
            std::string("/edge/features/default/isaan/ling*orm/ling?") + kEscapes);
}

TEST(FeatureUpdater, Outcomes) {
  const std::vector<std::pair<int, UpdateOutcome>> cases = {
      {200, UpdateOutcome::kApplied},     {201, UpdateOutcome::kApplied},
      {202, UpdateOutcome::kUnchanged},   {400, UpdateOutcome::kInvalid},
      {403, UpdateOutcome::kForbidden},   {404, UpdateOutcome::kNotFound},
      {412, UpdateOutcome::kNotPossible}, {503, UpdateOutcome::kUnavailable},
      {500, UpdateOutcome::kFailed},      {302, UpdateOutcome::kFailed}};
  TestServer server([&cases](const Request&, int n, TestServer::Reply& r) {
    r.Send(cases[n - 1].first, "", "Retry-After: 7\r\n");
  });
  const FeatureUpdater updater = Updater(server);
  for (const auto& [status, outcome] : cases) {
    const UpdateResult result = updater.Update("ling", {json(true)});
    EXPECT_EQ(result.outcome, outcome) << status;
    EXPECT_EQ(result.status, status);
    EXPECT_EQ(result.success(), status <= 202);
    EXPECT_EQ(result.retry_after.has_value(), status == 503);
  }
  EXPECT_EQ(server.request_count(), static_cast<int>(cases.size()));
}

TEST(FeatureUpdater, NetworkErrors) {
  FeatureUpdaterOptions options;
  options.edge_url = "http://127.0.0.1:1";
  options.api_key = "default/isaan/ling*orm";
  const UpdateResult result =
      FeatureUpdater::Create(options)->Update("ling", {json(true)});
  EXPECT_EQ(result.outcome, UpdateOutcome::kFailed);
  EXPECT_EQ(result.status, 0);
  EXPECT_FALSE(FeatureUpdater::Create({}).ok());
}

}  // namespace
}  // namespace featurehub::testing
