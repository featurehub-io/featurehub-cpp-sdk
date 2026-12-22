#ifndef FEATUREHUB_SRC_SEMVER_H_
#define FEATUREHUB_SRC_SEMVER_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace featurehub::internal {

// A SemVer 2.0.0 version. Its build metadata, which has no part in its
// precedence, is dropped.
struct Semver {
  uint64_t major = 0;
  uint64_t minor = 0;
  uint64_t patch = 0;
  std::vector<std::string> prerelease;

  // An optional leading "v", and a missing minor or patch is 0.
  static std::optional<Semver> Parse(std::string_view text);
  // SemVer precedence: negative, 0 or positive.
  int Compare(const Semver& other) const;
};

// A node-semver range, with its default options.
class SemverRange {
 public:
  // nullptr if the text is not a range.
  static std::shared_ptr<const SemverRange> Parse(std::string_view text);
  bool Contains(const Semver& version) const;

  struct Comparator {
    std::string op;                 // "" is equals
    std::optional<Semver> version;  // none is any version
    bool Test(const Semver& other) const;
    // <0.0.0-0, which no version satisfies
    bool IsNullSet() const;
  };

 private:
  // Alternatives, each the comparators a version must all satisfy.
  std::vector<std::vector<Comparator>> alternatives_;
};

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_SEMVER_H_
