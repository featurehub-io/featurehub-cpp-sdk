#include "src/context.h"

#include <gtest/gtest.h>

#include "absl/time/time.h"
#include "openfeature/value.h"

namespace featurehub::internal {
namespace {

using openfeature::EvaluationContext;
using openfeature::Value;

std::string HeaderOf(const EvaluationContext& context) {
  const auto mapped = MapEvaluationContext(context);
  EXPECT_TRUE(mapped.ok()) << mapped.status();
  return mapped.ok() ? ContextHeader(WireAttributes(*mapped)) : "";
}

TEST(Context, HeaderAndShaVectors) {
  struct Case {
    std::map<std::string, std::vector<std::string>> attributes;
    std::string header;
    std::string sha;
  };
  for (const Case& c : std::vector<Case>{
           {{}, "", "0"},
           {{{"userkey", {"fred"}}, {"country", {"nz"}}},
            "country=nz,userkey=fred",
            "bbaf44b81bc349603f38ece814e9b741fea50e58990db3bd24988ee69eec0603"},
           {{{"shop", {"a&b", "c d"}}},
            "shop=a%26b%2Cc%20d",
            "5f2930219932130037f572be9de4ae5cea89983dba663d9400437a63c1dea22c"},
           {{{"my key", {"x"}}, {"a,b=c", {"y"}}},
            "a%2Cb%3Dc=y,my%20key=x",
            "a9d1b1707b4d38824da99d1daf06a1b9b24f7d1397d0e138153a946f1575d40a"},
           {{{"name", {"Mary Jane+O'Neil ~*()!"}}},
            "name=Mary%20Jane%2BO'Neil%20~*()!",
            "ff5b8c6d2cc3bbebfc3285b9106b3b300082ecfc5db6d1e4e37e685d0dbbe653"},
           {{{"city", {"Zürich"}}, {"greeting", {"สวัสดี"}}},
            "city=Z%C3%BCrich,greeting=%E0%B8%AA%E0%B8%A7%E0%B8%B1%E0%B8%AA%E0%"
            "B8%94%E0%B8%B5",
            "d0f83f10b3e4f06cc9e3d57736c75f91dce1f16ed6035f0b430ccd7f37a50dce"},
           {{{"a!", {"1"}}, {"a ", {"2"}}},
            "a!=1,a%20=2",
            "16cab394e891c04ba620debb77279050b6a88e4b58da3bffeb286c4428289e72"},
           {{{"userkey", {"fred"}}, {"empty", {}}},
            "userkey=fred",
            "6a1d1fa42d1c1917552a255a940792205cb62cc2efd6613ab5a3f75d0038518b"},
       }) {
    EXPECT_EQ(ContextHeader(c.attributes), c.header);
    EXPECT_EQ(ContextSha(c.header), c.sha);
  }
}

TEST(Context, MapsValuesOfEveryType) {
  EXPECT_EQ(HeaderOf(EvaluationContext::Builder()
                         .WithAttribute("version", 3.0)
                         .WithAttribute("beta", true)
                         .WithAttribute("ratio", 0.5)
                         .Build()),
            "beta=true,ratio=0.5,version=3");
  const auto time = std::chrono::system_clock::time_point(
      std::chrono::milliseconds(1794883648456));
  EXPECT_EQ(HeaderOf(EvaluationContext::Builder()
                         .WithTargetingKey("lingling")
                         .WithAttribute("Country", "thailand")
                         .WithAttribute("fansSince", time)
                         .WithAttribute("absl", absl::FromChrono(time))
                         .WithAttribute("n", int64_t{9007199254740993})
                         .WithAttribute("gone", std::any())
                         .WithAttribute("null", Value())
                         .WithAttribute("cats", std::vector<std::string>{"uni", "tofu"})
                         .WithAttribute("ones", Value(std::vector<Value>{
                                                    Value(1), Value(), Value("b")}))
                         .WithAttribute("fhubWhenActive", "kept")
                         .Build()),
            "absl=2026-11-17T02%3A47%3A28Z,cats=uni%2Ctofu,country=thailand,"
            "fansSince=2026-11-17T02%3A47%3A28Z,fhubWhenActive=kept,"
            "n=9007199254740993,ones=1%2Cb,userkey=lingling");
}

TEST(Context, UserKey) {
  EXPECT_EQ(HeaderOf(EvaluationContext::Builder()
                         .WithAttribute("TargetingKEY", 28)
                         .Build()),
            "userkey=28");
  EXPECT_EQ(HeaderOf(EvaluationContext::Builder()
                         .WithTargetingKey("orm")
                         .WithAttribute("userKey", "ling")
                         .Build()),
            "userkey=orm");
}

TEST(Context, RefusesWhatFeatureHubCannotRepresent) {
  struct Pastry {};
  const std::vector<std::any> values = {
      Pastry{}, Value(std::map<std::string, Value>{{"nested", Value(true)}}),
      std::vector<Value>{Value(std::vector<Value>{Value(1)})},
      std::vector<std::any>{Pastry{}}};
  for (const std::any& value : values) {
    EXPECT_FALSE(MapEvaluationContext(
                     EvaluationContext::Builder().WithAttribute("shop", value).Build())
                     .ok());
  }
}

}  // namespace
}  // namespace featurehub::internal
