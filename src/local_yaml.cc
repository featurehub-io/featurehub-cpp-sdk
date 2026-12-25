#include "featurehub/local_yaml.h"

#include <yaml-cpp/yaml.h>

#include <cmath>
#include <system_error>
#include <utility>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "src/config.h"
#include "src/hash.h"
#include "src/js.h"
#include "src/repository_impl.h"

namespace featurehub {
namespace {

using nlohmann::json;

std::string ResolveFilename(std::string filename) {
  if (filename.empty()) filename = internal::Environment("FEATUREHUB_LOCAL_YAML");
  if (filename.empty()) filename = "featurehub-features.yaml";
  return filename;
}

json ToJson(const YAML::Node& node) {
  switch (node.Type()) {
    case YAML::NodeType::Map: {
      json object = json::object();
      for (const auto& entry : node) {
        object[entry.first.Scalar()] = ToJson(entry.second);
      }
      return object;
    }
    case YAML::NodeType::Sequence: {
      json array = json::array();
      for (const YAML::Node& element : node) array.push_back(ToJson(element));
      return array;
    }
    case YAML::NodeType::Scalar:
      break;
    default:
      return nullptr;
  }
  const std::string& text = node.Scalar();
  // A quoted scalar is a string, whatever it looks like.
  if (node.Tag() == "!" || node.Tag() == "tag:yaml.org,2002:str") return text;
  // YAML 1.2's core schema: yes and on are strings.
  if (text == "true" || text == "True" || text == "TRUE") return true;
  if (text == "false" || text == "False" || text == "FALSE") return false;
  if (text.empty() || text == "~" || text == "null" || text == "Null" ||
      text == "NULL") {
    return nullptr;
  }
  int64_t integer = 0;
  if (absl::SimpleAtoi(text, &integer) && text.find(' ') == std::string::npos) {
    return integer;
  }
  double number = 0;
  if (text.find_first_not_of("0123456789+-.eE") == std::string::npos &&
      absl::SimpleAtod(text, &number) && std::isfinite(number)) {
    // As JavaScript reads it, 1.0 is 1.
    if (std::trunc(number) == number && std::fabs(number) < 9007199254740992) {
      return static_cast<int64_t>(number);
    }
    return number;
  }
  return text;
}

// What is wrong, and where. Not the parser's message, which can quote the file.
std::string KindOf(const YAML::Exception& e) {
  if (dynamic_cast<const YAML::BadFile*>(&e) != nullptr) {
    return "it is missing or cannot be opened";
  }
  return e.mark.is_null()
             ? "it is not valid YAML"
             : absl::StrCat("it is not valid YAML at line ", e.mark.line + 1);
}

std::map<std::string, json> ReadValues(const std::string& filename,
                                       const LogHandler& log) {
  std::map<std::string, json> values;
  try {
    const YAML::Node root = YAML::LoadFile(filename);
    const YAML::Node flags = root.IsMap() ? root["flagValues"] : YAML::Node();
    if (!flags.IsMap()) {
      log(LogLevel::kWarning,
          absl::StrCat(filename, " has no flagValues map, so gives no values"));
      return values;
    }
    for (const auto& entry : flags) {
      values[entry.first.Scalar()] = ToJson(entry.second);
    }
  } catch (const YAML::Exception& e) {
    log(LogLevel::kWarning,
        absl::StrCat("could not read ", filename, ": ", KindOf(e)));
    values.clear();
  }
  return values;
}

bool IsText(const json& value, std::string_view text) {
  return value.is_string() &&
         absl::EqualsIgnoreCase(value.get_ref<const std::string&>(), text);
}

FeatureType DetectType(const json& value) {
  if (value.is_boolean() || IsText(value, "true") || IsText(value, "false")) {
    return FeatureType::kBoolean;
  }
  if (value.is_number()) return FeatureType::kNumber;
  if (value.is_structured()) return FeatureType::kJson;
  return FeatureType::kString;
}

json ConvertTo(FeatureType type, const json& value) {
  switch (type) {
    case FeatureType::kBoolean:
      return value == true || IsText(value, "true");
    case FeatureType::kNumber: {
      if (value.is_number()) return value;
      double number = 0;
      if (value.is_string() &&
          absl::SimpleAtod(value.get_ref<const std::string&>(), &number) &&
          std::isfinite(number)) {
        return number;
      }
      return nullptr;
    }
    case FeatureType::kString:
      if (value.is_null() || value.is_structured()) return nullptr;
      return internal::JsToString(value);
    case FeatureType::kJson:
      if (value.is_null() || value.is_string()) return value;
      return internal::DumpJson(value);
  }
  return nullptr;
}

}  // namespace

LocalYamlFeatureStore::LocalYamlFeatureStore(std::string filename,
                                             LogHandler log)
    : filename_(ResolveFilename(std::move(filename))),
      log_(log ? std::move(log) : internal::DefaultLog()) {}

absl::Status LocalYamlFeatureStore::Attach(
    const FeatureStoreTarget& target) {
  if (target.repository->impl().has_source_set()) {
    log_(LogLevel::kWarning,
         absl::StrCat("ignored the features in ", filename_,
                      ", as the environment's have already arrived"));
    return absl::OkStatus();
  }
  json features = json::array();
  for (const auto& [key, value] : ReadValues(filename_, log_)) {
    const FeatureType type = DetectType(value);
    features.push_back({{"id", internal::Sha256Hex(key).substr(0, 8)},
                        {"key", key},
                        {"l", false},
                        {"version", 0},
                        {"type", std::string(ToString(type))},
                        {"value", ConvertTo(type, value)}});
  }
  // A file that could not be read must not make the provider ready.
  if (!features.empty()) {
    target.repository->NotifyFeatures(features, FeatureSource::kStore);
  }
  return absl::OkStatus();
}

LocalYamlValueInterceptor::LocalYamlValueInterceptor()
    : LocalYamlValueInterceptor(Options()) {}

LocalYamlValueInterceptor::LocalYamlValueInterceptor(Options options)
    : options_(std::move(options)) {
  options_.filename = ResolveFilename(std::move(options_.filename));
  if (!options_.log) options_.log = internal::DefaultLog();
  stamp_ = Stamp(options_.filename);
  values_ = ReadValues(options_.filename, options_.log);
  checked_ = std::chrono::steady_clock::now();
}

LocalYamlValueInterceptor::FileStamp LocalYamlValueInterceptor::Stamp(
    const std::string& filename) {
  FileStamp stamp;
  std::error_code error;
  stamp.regular = std::filesystem::is_regular_file(filename, error);
  if (!stamp.regular) return stamp;
  stamp.modified = std::filesystem::last_write_time(filename, error);
  stamp.size = std::filesystem::file_size(filename, error);
  return stamp;
}

std::optional<json> LocalYamlValueInterceptor::Intercept(
    const FeatureState& feature) {
  const std::lock_guard<std::mutex> lock(mutex_);
  // Looked at when a flag is resolved, so there is no thread to manage.
  const auto now = std::chrono::steady_clock::now();
  if (options_.watch_for_changes && now - checked_ >= options_.watch_interval) {
    checked_ = now;
    const FileStamp stamp = Stamp(options_.filename);
    if (!(stamp == stamp_)) {
      stamp_ = stamp;
      values_ = ReadValues(options_.filename, options_.log);
    }
  }
  const auto it = values_.find(feature.key);
  if (it == values_.end()) return std::nullopt;
  return ConvertTo(feature.type, it->second);
}

}  // namespace featurehub
