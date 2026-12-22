#ifndef FEATUREHUB_SRC_JS_H_
#define FEATUREHUB_SRC_JS_H_

#include <chrono>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

// The conversions every FeatureHub SDK shares, which are JavaScript's.
namespace featurehub::internal {

using TimePoint = std::chrono::system_clock::time_point;
// One value of an evaluation context.
using Scalar = std::variant<std::string, double, int64_t, bool, TimePoint>;

// JavaScript's String(n): 3.0 is "3".
std::string JsNumberToString(double number);
std::string JsToString(const Scalar& value);
std::string JsToString(const nlohmann::json& value);

std::u16string Utf8ToUtf16(std::string_view text);
std::string Utf16ToUtf8(std::u16string_view text);
// Orders strings by UTF-16 code unit: negative, 0 or positive.
int CompareUtf16(std::string_view a, std::string_view b);

// JavaScript's encodeURIComponent.
std::string EncodeUriComponent(std::string_view text);

// Seconds since the epoch of an ISO-8601 date or date-time (UTC if it has no
// offset), or nullopt for anything else, dates that do not exist included.
std::optional<int64_t> ParseIsoDateTime(std::string_view text);
int64_t ToUnixSeconds(TimePoint time);
std::string FormatIsoDate(int64_t unix_seconds);      // YYYY-MM-DD
std::string FormatIsoDateTime(int64_t unix_seconds);  // YYYY-MM-DDTHH:MM:SSZ

// A JSON document, or nullopt if the text is not one.
std::optional<nlohmann::json> ParseJson(std::string_view text);
// JSON text. Never throws: invalid UTF-8 is replaced.
std::string DumpJson(const nlohmann::json& value);

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_JS_H_
