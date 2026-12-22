#ifndef FEATUREHUB_FEATURE_UPDATER_H_
#define FEATUREHUB_FEATURE_UPDATER_H_

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

#include "absl/status/statusor.h"

namespace featurehub {

struct FeatureUpdaterOptions {
  std::string edge_url;  // or FEATUREHUB_EDGE_URL
  std::string api_key;   // or FEATUREHUB_CLIENT_API_KEY, FEATUREHUB_SERVER_API_KEY
  std::map<std::string, std::string> headers;
  std::chrono::milliseconds request_timeout = std::chrono::seconds(3);
  std::string proxy;
  std::function<void(void* curl_easy_handle)> configure_curl;
};

// A change to a feature. Unset fields are left as they are.
struct FeatureUpdate {
  // The new value. A JSON feature's can be a JSON object or array, or its text.
  std::optional<nlohmann::json> value;
  // Removes the value (not possible for a BOOLEAN).
  bool clear_value = false;
  // true locks the feature and false unlocks it. A locked feature's value can
  // only be changed by unlocking it in the same update.
  std::optional<bool> lock;
};

enum class UpdateOutcome {
  kApplied,      // accepted; it reaches providers later, as any change does
  kUnchanged,    // the feature is already so
  kInvalid,      // nothing to change, or a value of the wrong type
  kForbidden,    // the key's service account lacks the permission
  kNotFound,     // no such key, environment or feature
  kNotPossible,  // the feature is locked, or a BOOLEAN's value was cleared
  kUnavailable,  // updates are blocked for now
  kFailed,       // any other status, a network error or a timeout
};

std::string_view ToString(UpdateOutcome outcome);

struct UpdateResult {
  UpdateOutcome outcome = UpdateOutcome::kFailed;
  int status = 0;  // the HTTP status; 0 for a network error or a timeout
  std::optional<std::chrono::seconds> retry_after;  // kUnavailable
  std::string message;

  bool success() const {
    return outcome == UpdateOutcome::kApplied ||
           outcome == UpdateOutcome::kUnchanged;
  }
};

// Changes features in FeatureHub, through Edge, for tests and test tools. It
// changes nothing locally: providers get the change as they get any other.
class FeatureUpdater {
 public:
  static absl::StatusOr<FeatureUpdater> Create(
      FeatureUpdaterOptions options = {});

  // Makes one request, and never retries it. Can be called from any thread.
  UpdateResult Update(std::string_view feature_key,
                      const FeatureUpdate& update) const;

 private:
  explicit FeatureUpdater(FeatureUpdaterOptions options);
  FeatureUpdaterOptions options_;
};

}  // namespace featurehub

#endif  // FEATUREHUB_FEATURE_UPDATER_H_
