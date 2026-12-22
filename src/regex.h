#ifndef FEATUREHUB_SRC_REGEX_H_
#define FEATUREHUB_SRC_REGEX_H_

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace featurehub::internal {

// A PCRE2 pattern over UTF-16 code units, as JavaScript's regular expressions
// are. Immutable, so it can be shared between threads.
class Regex {
 public:
  using Groups = std::vector<std::string>;  // "" for one that took no part

  // A pattern in PCRE2's own syntax; nullptr if it is invalid.
  static std::shared_ptr<const Regex> Compile(std::u16string_view pattern);
  // A JavaScript pattern, without flags; nullptr if it is invalid.
  static std::shared_ptr<const Regex> CompileJs(std::string_view pattern);

  // Whether the pattern is found anywhere in the text. A search that
  // backtracks without end is given up, and finds nothing.
  bool Search(std::string_view text) const;
  std::optional<Groups> Match(std::string_view text) const;
  std::string ReplaceAll(
      std::string_view text,
      const std::function<std::string(const Groups&)>& replacement,
      bool only_first = false) const;

 private:
  struct Code;
  explicit Regex(std::shared_ptr<const Code> code) : code_(std::move(code)) {}
  std::shared_ptr<const Code> code_;
};

// The JavaScript pattern in PCRE2's syntax, or nullopt if JavaScript would
// refuse it. Exposed for tests.
std::optional<std::u16string> TranslateJsRegex(std::u16string_view pattern);

// Keeps what is made from the strings in strategies (patterns, ranges), as
// they are used again and again.
template <typename T>
class Cache {
 public:
  template <typename Make>
  std::shared_ptr<const T> Get(std::string_view key, Make make) {
    const std::string name(key);
    {
      std::shared_lock lock(mutex_);
      const auto it = entries_.find(name);
      if (it != entries_.end()) return it->second;
    }
    std::shared_ptr<const T> made = make(key);
    std::unique_lock lock(mutex_);
    // Strategies hold few of these, but they do change over the years.
    if (entries_.size() >= 1000) entries_.clear();
    return entries_.emplace(name, std::move(made)).first->second;
  }

 private:
  std::shared_mutex mutex_;
  std::unordered_map<std::string, std::shared_ptr<const T>> entries_;
};

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_REGEX_H_
