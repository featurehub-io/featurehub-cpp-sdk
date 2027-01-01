#include <gtest/gtest.h>

#include "src/regex.h"
#include "src/semver.h"

namespace featurehub::internal {
namespace {

struct RegexCase {
  const char* pattern;
  const char* text;
  bool found;
};

// Each checked against Node.
TEST(Regex, SearchesAsJavaScriptDoes) {
  for (const RegexCase& c : std::vector<RegexCase>{
           {"ling", "ormlingorm", true},
           {"^(ling|orm)$", "ormkorn", false},
           {"(?<=ling)orm", "lingorm", true},
           {"(?<!ling)orm", "lingorm", false},
           {"orm(?!korn)", "ormkorn", false},
           {R"(\bling\b)", "orm ling", true},
           {R"(\d{3})", "12", false},
           {"a{,3}", "a{,3}", true},
           {"a{,3}", "aa", false},
           {"x{", "x{", true},
           {"]}", "]}", true},
           {R"(\Aling)", "ling", false},  // \A is an A
           {R"(\Aling)", "Aling", true},
           {R"(\h)", "h", true},
           {R"(\h)", " ", false},
           {R"([[:alpha:]])", "a", false},
           {R"([[:alpha:]])", "a]", true},
           {"[]", "a", false},
           {"a[]*", "a", true},
           {"^.$", "\r", false},
           {"^.$", "\u2028", false},
           {"ling$", "ling\n", false},
           {"^.$", "🍍", false},  // two UTF-16 code units
           {"^..$", "🍍", true},
           {"^[🍍]$", "🍍", false},
           {R"((a)|\1b)", "b", true},  // a group that took no part is empty
           {R"((?<name>o)rm\k<name>)", "ormo", true},
           {R"(\k<name>)", "k<name>", true},
           {R"(\u0e2b)", "หลิง", true},
           // rollout-strategies.yaml regex_vectors, 2.1.3 and 2.1.4
           {R"(^(?<a>x)\k<a>$)", "xx", true},
           {R"(^\x$)", "x", true},
           {R"(^\x4$)", "x4", true},
           {R"(^\x41$)", "A", true},
           {R"(^\u$)", "u", true},
           {R"(^\u12$)", "u12", true},
           {R"(^\u{2}$)", "uu", true},
           {R"(^[\u{2}]$)", "2", true},
           {R"(^\\u{2}$)", "\\uu", true},
           {R"(^\u0041$)", "A", true},
           {"หลิง", "คุณหลิงหลิง", true},
           {R"(\x6f\162m)", "orm", true},
           {R"(\101)", "A", true},
           {R"([\d-x])", "-", true},
           {R"([a\-z])", "m", false},
           {R"([\b])", "\b", true},
           {R"(\cJ)", "\n", true},
           {R"(\c1)", "\\c1", true},
           {R"(\w)", "é", false},
           {R"([^\W\d])", "7", false},
           {"(?=a)*b", "b", true},
           {"", "", true},
       }) {
    const auto regex = Regex::CompileJs(c.pattern);
    ASSERT_NE(regex, nullptr) << c.pattern;
    EXPECT_EQ(regex->Search(c.text), c.found) << c.pattern << " in " << c.text;
  }
}

TEST(Regex, RefusesWhatJavaScriptDoes) {
  for (const char* const pattern :
       {"(", ")", "[a", "*", "a**", "a++", "a{2}{3}", "{1}", "(?>a)", "(*ACCEPT)",
        "(?#c)", "(?R)", "(?P<a>b)", "^*", R"(\b+)", "(?<=a)*", "[z-a]", "\\",
        "(?<a>x)(?<a>y)", R"((?<a>x)\k<b>)", "a{3,2}", "a|*"}) {
    EXPECT_EQ(Regex::CompileJs(pattern), nullptr) << pattern;
  }
}

TEST(Regex, GivesUpOnEndlessBacktracking) {
  const auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(Regex::CompileJs("^(o+)+$")->Search(std::string(200, 'o') + "!"));
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
}

TEST(Semver, VersionsThatAreNot) {
  for (const char* const text : {"1.2.3.4", "01.2.3", "1.2.03", " 1.2.3", "1.2.x",
                                 "x.y", "", "1.2-beta", "1.2.3-01", "V1.2.3"}) {
    EXPECT_FALSE(Semver::Parse(text)) << text;
  }
}

TEST(Semver, Precedence) {
  const std::vector<std::string> ascending = {
      "1.0.0-alpha",  "1.0.0-alpha.1", "1.0.0-alpha.beta", "1.0.0-beta",
      "1.0.0-beta.2", "1.0.0-beta.11", "1.0.0-rc.1",       "v1",
      "1.2",          "1.10.0+uni"};
  for (size_t i = 1; i < ascending.size(); ++i) {
    EXPECT_LT(Semver::Parse(ascending[i - 1])
                  ->Compare(*Semver::Parse(ascending[i])),
              0)
        << ascending[i];
  }
  EXPECT_EQ(Semver::Parse("1.2.3+tofu")->Compare(*Semver::Parse("v1.2.3")), 0);
}

struct RangeCase {
  const char* range;
  const char* version;
  bool contains;
};

// From node-semver's own tests.
TEST(Semver, Ranges) {
  for (const RangeCase& c : std::vector<RangeCase>{
           {"1.0.0 - 2.0.0", "1.2.3", true},
           {"^1.2.3+build", "1.3.0", true},
           {"1.2.3-pre+asdf - 2.4.3-pre+asdf", "2.4.3-alpha", true},
           {">1.0.0", "1.0.1-beta", false},
           {"", "1.0.0", true},
           {"*", "1.2.3", true},
           {"*", "1.2.3-foo", false},
           {">= 1.0.0", "1.1.0", true},
           {">=\t1.0.0", "1.0.0", true},
           {"0.1.20 || 1.2.4", "1.2.4", true},
           {">=0.2.3 || <0.0.1", "0.0.0", true},
           {"2.x.x", "2.1.3", true},
           {"1.2.x || 2.x", "3.0.0", false},
           {"~2.4", "2.4.5", true},
           {"~>3.2.1", "3.2.2", true},
           {"~ 1.0", "1.0.2", true},
           {"~v0.5.4-pre", "0.5.5", true},
           {"^0.1", "0.1.2", true},
           {"^0.0.1", "0.0.2", false},
           {"^1.2.3-beta.2", "1.2.3-beta.4", true},
           {"^1.2.3-beta.2", "1.2.4-beta.4", false},
           {"<=2.x", "2.9.9", true},
           {">1.2", "1.2.8", false},
           {">1.2", "1.3.0", true},
           {"<1.2", "1.2.0-pre", false},
           {"=0.7.x", "0.7.2", true},
           {">*", "1.0.0", false},
           {"x - 1.0.0", "0.9.7", true},
           {"1.x - 1.x", "1.9.7", true},
           {"1.0.0 - x", "1.9.7", true},
           {"<0.0.0-0 || ^1.0.0", "1.1.0", true},
           // rollout-strategies.yaml vectors, 2.1.5
           {"^1.2+build", "1.3.0", true},
           {"^1.2+build", "2.0.0", false},
           {"* || >=1.2.3-beta", "1.2.3-beta", false},
           {">=0.0.0 || >=1.2.3-beta", "1.2.3-beta", false},
           {">=1.2.3-beta || ^3.0.0", "1.2.3-beta", true},
       }) {
    const auto range = SemverRange::Parse(c.range);
    ASSERT_NE(range, nullptr) << c.range;
    EXPECT_EQ(range->Contains(*Semver::Parse(c.version)), c.contains)
        << c.range << " and " << c.version;
  }
  for (const char* const text : {"not a range", "1.2.3.4", ">x.2.3", "1.x.3",
                                 "^1.2.3 kwong", "9007199254740993.0.0"}) {
    EXPECT_EQ(SemverRange::Parse(text), nullptr) << text;
  }
}

}  // namespace
}  // namespace featurehub::internal
