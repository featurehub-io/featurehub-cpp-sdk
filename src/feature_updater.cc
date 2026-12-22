#include "featurehub/feature_updater.h"

#include <curl/curl.h>

#include <algorithm>
#include <ctime>
#include <utility>

#include "absl/status/status.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "src/config.h"
#include "src/http.h"
#include "src/js.h"

namespace featurehub {
namespace {

std::optional<std::chrono::seconds> ParseRetryAfter(const std::string& text) {
  if (text.empty()) return std::nullopt;
  int64_t seconds = 0;
  if (absl::SimpleAtoi(text, &seconds)) {
    if (seconds < 0) return std::nullopt;
    return std::chrono::seconds(seconds);
  }
  const time_t date = curl_getdate(text.c_str(), nullptr);
  if (date == -1) return std::nullopt;
  return std::chrono::seconds(
      std::max<int64_t>(0, static_cast<int64_t>(date - std::time(nullptr))));
}

UpdateOutcome OutcomeOf(int status) {
  switch (status) {
    case 200:
    case 201:
      return UpdateOutcome::kApplied;
    case 202:
      return UpdateOutcome::kUnchanged;
    case 400:
      return UpdateOutcome::kInvalid;
    case 403:
      return UpdateOutcome::kForbidden;
    case 404:
      return UpdateOutcome::kNotFound;
    case 412:
      return UpdateOutcome::kNotPossible;
    case 503:
      return UpdateOutcome::kUnavailable;
    default:
      return UpdateOutcome::kFailed;
  }
}

}  // namespace

std::string_view ToString(UpdateOutcome outcome) {
  switch (outcome) {
    case UpdateOutcome::kApplied:
      return "applied";
    case UpdateOutcome::kUnchanged:
      return "unchanged";
    case UpdateOutcome::kInvalid:
      return "invalid";
    case UpdateOutcome::kForbidden:
      return "forbidden";
    case UpdateOutcome::kNotFound:
      return "notFound";
    case UpdateOutcome::kNotPossible:
      return "notPossible";
    case UpdateOutcome::kUnavailable:
      return "unavailable";
    case UpdateOutcome::kFailed:
      return "failed";
  }
  return "failed";
}

FeatureUpdater::FeatureUpdater(FeatureUpdaterOptions options)
    : options_(std::move(options)) {}

absl::StatusOr<FeatureUpdater> FeatureUpdater::Create(
    FeatureUpdaterOptions options) {
  if (absl::Status status =
          internal::ResolveEdge(&options.edge_url, &options.api_key);
      !status.ok()) {
    return status;
  }
  if (options.edge_url.empty()) {
    return absl::InvalidArgumentError("set an Edge URL and API key");
  }
  if (absl::Status status = internal::CheckHeaders(options.headers);
      !status.ok()) {
    return status;
  }
  return FeatureUpdater(std::move(options));
}

UpdateResult FeatureUpdater::Update(std::string_view feature_key,
                                    const FeatureUpdate& update) const {
  nlohmann::json body = nlohmann::json::object();
  if (update.value && !update.value->is_null()) {
    // A JSON feature's value is its text.
    body["value"] = update.value->is_structured()
                        ? nlohmann::json(internal::DumpJson(*update.value))
                        : *update.value;
  } else if (update.value || update.clear_value) {
    body["updateValue"] = true;
  }
  if (update.lock) body["lock"] = *update.lock;

  internal::HttpRequest request;
  request.method = "PUT";
  request.url = internal::EdgeUrl(
      options_.edge_url,
      absl::StrCat("/features/", options_.api_key, "/",
                   internal::EncodeUriComponent(feature_key)),
      {});
  request.headers = internal::ExtraHeaders(options_.headers);
  request.headers.emplace_back("Content-Type", "application/json");
  request.body = internal::DumpJson(body);
  request.total_timeout = options_.request_timeout;
  request.proxy = options_.proxy;
  request.configure_curl = options_.configure_curl;
  internal::HttpClient http;
  const internal::HttpResponse response = http.Perform(request);

  UpdateResult result;
  if (response.end != internal::HttpResponse::End::kComplete) {
    result.message = response.error;
    return result;
  }
  result.status = response.status;
  result.outcome = OutcomeOf(response.status);
  result.message = absl::StrCat("HTTP ", response.status);
  if (result.outcome == UpdateOutcome::kUnavailable) {
    result.retry_after = ParseRetryAfter(response.Header("retry-after"));
  }
  return result;
}

}  // namespace featurehub
