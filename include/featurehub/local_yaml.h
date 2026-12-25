#ifndef FEATUREHUB_LOCAL_YAML_H_
#define FEATUREHUB_LOCAL_YAML_H_

#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "featurehub/interceptor.h"
#include "featurehub/logger.h"
#include "featurehub/store.h"

// Feature values from a local YAML file, for development and testing:
//
//   flagValues:
//     welcome-title: Hello
//     dark-mode: true
//     page-size: 25
//     checkout: {provider: "acme"}
//
// The file is the one named; or else the FEATUREHUB_LOCAL_YAML environment
// variable's; or else featurehub-features.yaml in the current directory. A file
// that is missing or malformed gives no values.
//
// Used together, the store creates the flags in the file and the interceptor
// supplies their values. The interceptor alone overrides FeatureHub's.
namespace featurehub {

// Supplies the file's entries as features. They last until FeatureHub's
// features arrive, if the provider also connects to FeatureHub.
class LocalYamlFeatureStore : public FeatureStore {
 public:
  explicit LocalYamlFeatureStore(std::string filename = "",
                                 LogHandler log = nullptr);
  absl::Status Attach(const FeatureStoreTarget& target) override;

 private:
  std::string filename_;
  LogHandler log_;
};

// Overrides features' values with the file's, locked features included.
class LocalYamlValueInterceptor : public ValueInterceptor {
 public:
  struct Options {
    std::string filename;
    // Reads the file again when it changes.
    bool watch_for_changes = false;
    // How often to look for a change.
    std::chrono::milliseconds watch_interval{500};
    LogHandler log;
  };

  LocalYamlValueInterceptor();
  explicit LocalYamlValueInterceptor(Options options);
  std::optional<nlohmann::json> Intercept(const FeatureState& feature) override;

 private:
  struct FileStamp {
    bool regular = false;
    std::filesystem::file_time_type modified;
    uintmax_t size = 0;
    bool operator==(const FileStamp& other) const {
      return regular == other.regular && modified == other.modified &&
             size == other.size;
    }
  };
  static FileStamp Stamp(const std::string& filename);

  Options options_;
  std::mutex mutex_;
  std::map<std::string, nlohmann::json> values_;
  FileStamp stamp_;
  std::chrono::steady_clock::time_point checked_;
};

}  // namespace featurehub

#endif  // FEATUREHUB_LOCAL_YAML_H_
