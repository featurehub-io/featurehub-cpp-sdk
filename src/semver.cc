#include "src/semver.h"

#include <algorithm>
#include <functional>

#include "absl/strings/ascii.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "src/js.h"
#include "src/regex.h"

// The range parsing is a port of node-semver 7's Range and Comparator with
// their default options (not loose, includePrerelease false): the same
// patterns and the same rewriting steps, so a range means what it means there.
namespace featurehub::internal {
namespace {

using Groups = Regex::Groups;
using Comparator = SemverRange::Comparator;

// JavaScript's Number.MAX_SAFE_INTEGER, the largest part node-semver accepts,
// and the longest version it does.
constexpr uint64_t kMaxNumber = (uint64_t{1} << 53) - 1;
constexpr size_t kMaxLength = 256;

struct Patterns {
  using Pattern = std::shared_ptr<const Regex>;
  Pattern version, partial, whitespace, build, hyphen, comparator_trim,
      tilde_trim, tilde, caret, xrange, star, comparator;

  static const Patterns& Get() {
    static const Patterns* const patterns = new Patterns();
    return *patterns;
  }

 private:
  Patterns() {
    const std::string numeric = R"(0|[1-9]\d*)";
    const std::string id = R"((?:\d*[a-zA-Z-][a-zA-Z0-9-]*|0|[1-9]\d*))";
    const std::string loose_id = R"((?:\d*[a-zA-Z-][a-zA-Z0-9-]*|\d+))";
    const std::string pre = absl::StrCat("(?:-(", id, R"((?:\.)", id, ")*))");
    const std::string build_text =
        R"((?:\+(?:[a-zA-Z0-9-]+(?:\.[a-zA-Z0-9-]+)*)))";
    const std::string full =
        absl::StrCat("v?(", numeric, R"()\.()", numeric, R"()\.()", numeric,
                     ")", pre, "?", build_text, "?");
    const std::string loose =
        absl::StrCat(R"([v= ]*\d+\.\d+\.\d+(?:-?)", loose_id, R"((?:\.)",
                     loose_id, ")*)?", build_text, "?");
    const std::string op = "((?:<|>)?=?)";
    const std::string xid = absl::StrCat("(", numeric, R"(|x|X|\*))");
    // Four groups: major, minor, patch and pre-release.
    const std::string xr =
        absl::StrCat("[v= ]*", xid, R"((?:\.)", xid, R"((?:\.)", xid, pre, "?",
                     build_text, "?)?)?");
    version = Make(absl::StrCat("^", full, "$"));
    partial = Make(R"(^v?\d+(\.\d+)?$)");
    whitespace = Make(R"(\s+)");
    build = Make(build_text);
    hyphen = Make(absl::StrCat("^(", xr, ") - (", xr, ")$"));
    comparator_trim =
        Make(absl::StrCat("( ?)", op, " ?(", loose, "|", xr, ")"));
    tilde_trim = Make("~>? ");
    tilde = Make(absl::StrCat("^~>?", xr, "$"));
    caret = Make(absl::StrCat(R"(^\^)", xr, "$"));
    xrange = Make(absl::StrCat("^", op, xr, "$"));
    star = Make(R"([<>]?=?\*)");
    comparator = Make(absl::StrCat("^", op, "(", full, ")$"));
  }

  static Pattern Make(const std::string& js) { return Regex::CompileJs(js); }
};

std::optional<Semver> ParseFull(std::string_view text) {
  if (text.size() > kMaxLength) return std::nullopt;
  const auto parts = Patterns::Get().version->Match(text);
  if (!parts) return std::nullopt;
  Semver version;
  uint64_t* const numbers[] = {&version.major, &version.minor, &version.patch};
  for (int i = 0; i < 3; ++i) {
    if (!absl::SimpleAtoi((*parts)[i + 1], numbers[i]) ||
        *numbers[i] > kMaxNumber) {
      return std::nullopt;
    }
  }
  if (!(*parts)[4].empty()) {
    version.prerelease = absl::StrSplit((*parts)[4], '.');
  }
  return version;
}

template <typename T>
int Order(const T& a, const T& b) {
  return a < b ? -1 : b < a ? 1 : 0;
}

bool IsNumeric(std::string_view text) {
  return std::all_of(text.begin(), text.end(), [](unsigned char c) {
    return absl::ascii_isdigit(c);
  });
}

int CompareIdentifiers(const std::string& a, const std::string& b) {
  const bool a_numeric = IsNumeric(a);
  const bool b_numeric = IsNumeric(b);
  if (a_numeric != b_numeric) return a_numeric ? -1 : 1;
  // Numbers have no leading zeros, so a longer one is larger.
  if (a_numeric && a.size() != b.size()) return Order(a.size(), b.size());
  return Order(a, b);
}

// Whether a part of a version is missing or a wildcard.
bool IsX(std::string_view part) {
  return part.empty() || part == "x" || part == "X" || part == "*";
}

// The part plus one. One that is too large is left, and is then refused as a
// version.
std::string Next(const std::string& part) {
  uint64_t number = 0;
  if (!absl::SimpleAtoi(part, &number)) return part;
  return absl::StrCat(number + 1);
}

std::string WithPrerelease(const std::string& prerelease) {
  return prerelease.empty() ? "" : absl::StrCat("-", prerelease);
}

// ~1 is 1.x, ~1.2 is 1.2.x, ~1.2.3 is >=1.2.3 <1.3.0-0
std::string ReplaceTilde(const Groups& g) {
  if (IsX(g[1])) return "";
  if (IsX(g[2])) {
    return absl::StrCat(">=", g[1], ".0.0 <", Next(g[1]), ".0.0-0");
  }
  const std::string patch =
      IsX(g[3]) ? "0" : absl::StrCat(g[3], WithPrerelease(g[4]));
  return absl::StrCat(">=", g[1], ".", g[2], ".", patch, " <", g[1], ".",
                      Next(g[2]), ".0-0");
}

// ^1.2.3 is >=1.2.3 <2.0.0-0, ^0.2.3 is >=0.2.3 <0.3.0-0, ^0.0.3 is
// >=0.0.3 <0.0.4-0
std::string ReplaceCaret(const Groups& g) {
  if (IsX(g[1])) return "";
  std::string below = absl::StrCat(Next(g[1]), ".0.0-0");
  if (IsX(g[2])) return absl::StrCat(">=", g[1], ".0.0 <", below);
  std::string patch = "0";
  if (g[1] == "0") below = absl::StrCat("0.", Next(g[2]), ".0-0");
  if (!IsX(g[3])) {
    patch = absl::StrCat(g[3], WithPrerelease(g[4]));
    if (g[1] == "0" && g[2] == "0") {
      below = absl::StrCat("0.0.", Next(g[3]), "-0");
    }
  }
  return absl::StrCat(">=", g[1], ".", g[2], ".", patch, " <", below);
}

// 1.x is >=1.0.0 <2.0.0-0, >1.2 is >=1.3.0, <=1.2 is <1.3.0-0, * is any
std::string ReplaceXRange(const Groups& g) {
  const std::string& op = g[1];
  // With all three parts it stays as it is; a number after a wildcard (1.x.3)
  // does too, and is then refused as a version.
  if (!IsX(g[4]) || (IsX(g[2]) && !IsX(g[3]))) return g[0];
  if (IsX(g[2])) return op == ">" || op == "<" ? "<0.0.0-0" : "*";
  std::string from = absl::StrCat(g[2], ".0.0");
  std::string next = absl::StrCat(Next(g[2]), ".0.0");
  if (!IsX(g[3])) {
    from = absl::StrCat(g[2], ".", g[3], ".0");
    next = absl::StrCat(g[2], ".", Next(g[3]), ".0");
  }
  if (op == ">") return absl::StrCat(">=", next);
  if (op == ">=") return absl::StrCat(">=", from);
  if (op == "<") return absl::StrCat("<", from, "-0");
  if (op == "<=") return absl::StrCat("<", next, "-0");
  return absl::StrCat(">=", from, " <", next, "-0");
}

// 1.2.3 - 2.3.4 is >=1.2.3 <=2.3.4, 1.2 - 2.3 is >=1.2.0 <2.4.0-0
std::string ReplaceHyphen(const Groups& g) {
  std::string from;
  if (IsX(g[2])) {
    from = "";
  } else if (IsX(g[3])) {
    from = absl::StrCat(">=", g[2], ".0.0");
  } else if (IsX(g[4])) {
    from = absl::StrCat(">=", g[2], ".", g[3], ".0");
  } else {
    from = absl::StrCat(">=", g[1]);
  }
  std::string to;
  if (IsX(g[7])) {
    to = "";
  } else if (IsX(g[8])) {
    to = absl::StrCat("<", Next(g[7]), ".0.0-0");
  } else if (IsX(g[9])) {
    to = absl::StrCat("<", g[7], ".", Next(g[8]), ".0-0");
  } else if (!g[10].empty()) {
    to = absl::StrCat("<=", g[7], ".", g[8], ".", g[9], "-", g[10]);
  } else {
    to = absl::StrCat("<=", g[6]);
  }
  return std::string(absl::StripAsciiWhitespace(absl::StrCat(from, " ", to)));
}

std::string ReplaceWords(std::string_view text,
                         const std::function<std::string(std::string)>& edit) {
  std::vector<std::string> words = absl::StrSplit(text, ' ', absl::SkipEmpty());
  for (std::string& word : words) word = edit(word);
  return absl::StrJoin(words, " ");
}

// node-semver's Range.parseRange: the comparators of one alternative, or
// nullopt if it is invalid.
std::optional<std::vector<Comparator>> ParseComparators(std::string text) {
  const Patterns& p = Patterns::Get();
  text = p.build->ReplaceAll(text, [](const Groups&) { return ""; });
  text = p.hyphen->ReplaceAll(text, ReplaceHyphen);
  text = p.comparator_trim->ReplaceAll(  // "> 1.2.3" is ">1.2.3"
      text, [](const Groups& g) { return absl::StrCat(g[1], g[2], g[3]); });
  text = p.tilde_trim->ReplaceAll(text, [](const Groups&) { return "~"; });
  text = absl::StrReplaceAll(text, {{"^ ", "^"}});
  text = ReplaceWords(text, [&p](std::string word) {
    return p.caret->ReplaceAll(word, ReplaceCaret);
  });
  text = ReplaceWords(text, [&p](std::string word) {
    return p.tilde->ReplaceAll(word, ReplaceTilde);
  });
  text = ReplaceWords(text, [&p](std::string word) -> std::string {
    word = p.xrange->ReplaceAll(word, ReplaceXRange);
    // "any version" adds nothing to the other comparators
    word = p.star->ReplaceAll(
        word, [](const Groups&) { return ""; }, /*only_first=*/true);
    return word == ">=0.0.0" ? "" : word;
  });

  std::vector<Comparator> comparators;
  for (std::string_view word : absl::StrSplit(text, ' ', absl::SkipEmpty())) {
    const auto parts = p.comparator->Match(word);
    if (!parts) return std::nullopt;
    auto version = ParseFull((*parts)[2]);
    if (!version) return std::nullopt;
    comparators.push_back(
        {(*parts)[1] == "=" ? "" : (*parts)[1], std::move(version)});
  }
  for (const Comparator& comparator : comparators) {
    if (comparator.IsNullSet()) return std::vector<Comparator>{comparator};
  }
  if (comparators.empty()) comparators.emplace_back();
  return comparators;
}

}  // namespace

std::optional<Semver> Semver::Parse(std::string_view text) {
  std::string full(text);
  if (const auto parts = Patterns::Get().partial->Match(text)) {
    absl::StrAppend(&full, (*parts)[1].empty() ? ".0.0" : ".0");
  }
  return ParseFull(full);
}

int Semver::Compare(const Semver& other) const {
  if (major != other.major) return Order(major, other.major);
  if (minor != other.minor) return Order(minor, other.minor);
  if (patch != other.patch) return Order(patch, other.patch);
  // A pre-release is lower than its release.
  if (prerelease.empty() || other.prerelease.empty()) {
    return Order(other.prerelease.size(), prerelease.size());
  }
  const size_t shared = std::min(prerelease.size(), other.prerelease.size());
  for (size_t i = 0; i < shared; ++i) {
    const int order = CompareIdentifiers(prerelease[i], other.prerelease[i]);
    if (order != 0) return order;
  }
  return Order(prerelease.size(), other.prerelease.size());
}

bool SemverRange::Comparator::Test(const Semver& other) const {
  if (!version) return true;
  const int order = other.Compare(*version);
  if (op == ">") return order > 0;
  if (op == ">=") return order >= 0;
  if (op == "<") return order < 0;
  if (op == "<=") return order <= 0;
  return order == 0;
}

bool SemverRange::Comparator::IsNullSet() const {
  return op == "<" && version && version->Compare({0, 0, 0, {"0"}}) == 0;
}

std::shared_ptr<const SemverRange> SemverRange::Parse(std::string_view text) {
  const std::string spaced = Patterns::Get().whitespace->ReplaceAll(
      text, [](const Groups&) { return " "; });
  std::vector<std::vector<Comparator>> alternatives;
  std::vector<std::vector<Comparator>> satisfiable;
  for (std::string_view part : absl::StrSplit(spaced, "||")) {
    auto comparators =
        ParseComparators(std::string(absl::StripAsciiWhitespace(part)));
    if (!comparators) return nullptr;
    if (!comparators->front().IsNullSet()) satisfiable.push_back(*comparators);
    alternatives.push_back(*std::move(comparators));
  }
  auto range = std::make_shared<SemverRange>();
  if (satisfiable.empty()) {
    range->alternatives_ = {alternatives.front()};
    return range;
  }
  // If an alternative is "any version", node-semver makes that the whole
  // range, which drops the pre-releases the others name.
  for (const auto& comparators : satisfiable) {
    if (comparators.size() == 1 && !comparators.front().version) {
      range->alternatives_ = {comparators};
      return range;
    }
  }
  range->alternatives_ = std::move(satisfiable);
  return range;
}

bool SemverRange::Contains(const Semver& version) const {
  return std::any_of(
      alternatives_.begin(), alternatives_.end(),
      [&version](const std::vector<Comparator>& all) {
        if (!std::all_of(all.begin(), all.end(), [&version](const auto& c) {
              return c.Test(version);
            })) {
          return false;
        }
        // A pre-release must also be named by a comparator, as one of the same
        // major.minor.patch.
        return version.prerelease.empty() ||
               std::any_of(all.begin(), all.end(), [&version](const auto& c) {
                 return c.version && !c.version->prerelease.empty() &&
                        c.version->major == version.major &&
                        c.version->minor == version.minor &&
                        c.version->patch == version.patch;
               });
      });
}

}  // namespace featurehub::internal
