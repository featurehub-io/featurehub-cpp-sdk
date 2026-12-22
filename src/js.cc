#include "src/js.h"

#include <cmath>
#include <cstring>

#include "absl/strings/ascii.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"

namespace featurehub::internal {

std::string JsNumberToString(double number) {
  if (std::isnan(number)) return "NaN";
  if (std::isinf(number)) return number > 0 ? "Infinity" : "-Infinity";
  if (number == 0) return "0";

  // The fewest digits that read back as the number, and its exponent. absl's
  // formatting and parsing do not depend on the locale.
  std::string text;
  for (int precision = 0; precision <= 16; ++precision) {
    text = absl::StrFormat("%.*e", precision, std::fabs(number));
    double parsed = 0;
    if (absl::SimpleAtod(text, &parsed) && parsed == std::fabs(number)) break;
  }
  const size_t e = text.find('e');
  std::string digits = text.substr(0, 1);
  if (e > 2) digits += text.substr(2, e - 2);
  int exponent = 0;
  (void)absl::SimpleAtoi(text.substr(e + 1), &exponent);

  const int point = exponent + 1;  // where the decimal point goes
  const int count = static_cast<int>(digits.size());
  std::string result = number < 0 ? "-" : "";
  if (count <= point && point <= 21) {
    absl::StrAppend(&result, digits, std::string(point - count, '0'));
  } else if (0 < point && point <= 21) {
    absl::StrAppend(&result, digits.substr(0, point), ".",
                    digits.substr(point));
  } else if (-6 < point && point <= 0) {
    absl::StrAppend(&result, "0.", std::string(-point, '0'), digits);
  } else {
    absl::StrAppend(&result, digits.substr(0, 1));
    if (count > 1) absl::StrAppend(&result, ".", digits.substr(1));
    absl::StrAppend(&result, "e", exponent > 0 ? "+" : "-",
                    std::abs(exponent));
  }
  return result;
}

std::string JsToString(const Scalar& value) {
  struct Visitor {
    std::string operator()(const std::string& v) const { return v; }
    std::string operator()(double v) const { return JsNumberToString(v); }
    std::string operator()(int64_t v) const { return absl::StrCat(v); }
    std::string operator()(bool v) const { return v ? "true" : "false"; }
    std::string operator()(TimePoint v) const {
      return FormatIsoDateTime(ToUnixSeconds(v));
    }
  };
  return std::visit(Visitor{}, value);
}

std::string JsToString(const nlohmann::json& value) {
  switch (value.type()) {
    case nlohmann::json::value_t::string:
      return value.get_ref<const std::string&>();
    case nlohmann::json::value_t::boolean:
      return value.get<bool>() ? "true" : "false";
    case nlohmann::json::value_t::number_integer:
      return absl::StrCat(value.get<int64_t>());
    case nlohmann::json::value_t::number_unsigned:
      return absl::StrCat(value.get<uint64_t>());
    case nlohmann::json::value_t::number_float:
      return JsNumberToString(value.get<double>());
    default:
      return DumpJson(value);
  }
}

std::u16string Utf8ToUtf16(std::string_view text) {
  std::u16string result;
  result.reserve(text.size());
  size_t i = 0;
  while (i < text.size()) {
    const auto lead = static_cast<unsigned char>(text[i]);
    uint32_t code = 0xFFFD;
    size_t length = 1;
    if (lead < 0x80) {
      code = lead;
    } else {
      const size_t expected = lead >= 0xF0 && lead <= 0xF4   ? 4
                              : lead >= 0xE0 && lead <= 0xEF ? 3
                              : lead >= 0xC2 && lead <= 0xDF ? 2
                                                             : 0;
      if (expected != 0 && i + expected <= text.size()) {
        uint32_t decoded = lead & (0xFF >> (expected + 1));
        bool valid = true;
        for (size_t j = 1; j < expected; ++j) {
          const auto next = static_cast<unsigned char>(text[i + j]);
          valid = valid && (next & 0xC0) == 0x80;
          decoded = decoded << 6 | (next & 0x3F);
        }
        static constexpr uint32_t kMinimum[] = {0, 0, 0x80, 0x800, 0x10000};
        if (valid && decoded >= kMinimum[expected] && decoded <= 0x10FFFF &&
            (decoded < 0xD800 || decoded > 0xDFFF)) {
          code = decoded;
          length = expected;
        }
      }
    }
    if (code >= 0x10000) {
      code -= 0x10000;
      result.push_back(static_cast<char16_t>(0xD800 + (code >> 10)));
      result.push_back(static_cast<char16_t>(0xDC00 + (code & 0x3FF)));
    } else {
      result.push_back(static_cast<char16_t>(code));
    }
    i += length;
  }
  return result;
}

std::string Utf16ToUtf8(std::u16string_view text) {
  std::string result;
  result.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    uint32_t code = text[i];
    if (code >= 0xD800 && code <= 0xDBFF && i + 1 < text.size() &&
        text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
      code = 0x10000 + ((code - 0xD800) << 10) + (text[++i] - 0xDC00);
    } else if (code >= 0xD800 && code <= 0xDFFF) {
      code = 0xFFFD;
    }
    if (code < 0x80) {
      result.push_back(static_cast<char>(code));
    } else if (code < 0x800) {
      result.push_back(static_cast<char>(0xC0 | code >> 6));
      result.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else if (code < 0x10000) {
      result.push_back(static_cast<char>(0xE0 | code >> 12));
      result.push_back(static_cast<char>(0x80 | (code >> 6 & 0x3F)));
      result.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
      result.push_back(static_cast<char>(0xF0 | code >> 18));
      result.push_back(static_cast<char>(0x80 | (code >> 12 & 0x3F)));
      result.push_back(static_cast<char>(0x80 | (code >> 6 & 0x3F)));
      result.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
  }
  return result;
}

int CompareUtf16(std::string_view a, std::string_view b) {
  return Utf8ToUtf16(a).compare(Utf8ToUtf16(b));
}

std::string EncodeUriComponent(std::string_view text) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string result;
  result.reserve(text.size());
  for (const char c : text) {
    if (absl::ascii_isalnum(static_cast<unsigned char>(c)) ||
        (c != '\0' && std::strchr("-_.!~*'()", c) != nullptr)) {
      result.push_back(c);
    } else {
      const auto byte = static_cast<unsigned char>(c);
      result.push_back('%');
      result.push_back(kHex[byte >> 4]);
      result.push_back(kHex[byte & 0xF]);
    }
  }
  return result;
}

namespace {

// Howard Hinnant's algorithms for the proleptic Gregorian calendar.
int64_t DaysFromCivil(int64_t year, int month, int day) {
  year -= month <= 2 ? 1 : 0;
  const int64_t era = (year >= 0 ? year : year - 399) / 400;
  const int64_t yoe = year - era * 400;
  const int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}

int64_t FloorDivide(int64_t a, int64_t b) {
  return a / b - (a % b < 0 ? 1 : 0);
}

int DaysInMonth(int year, int month) {
  static constexpr int kDays[] = {31, 28, 31, 30, 31, 30,
                                  31, 31, 30, 31, 30, 31};
  const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
  return month == 2 && leap ? 29 : kDays[month - 1];
}

// Reads the fixed-width fields of a date-time.
class FieldReader {
 public:
  explicit FieldReader(std::string_view text) : text_(text) {}
  bool Digits(int count, int* value) {
    if (text_.size() < static_cast<size_t>(count)) return false;
    *value = 0;
    for (int i = 0; i < count; ++i) {
      if (!absl::ascii_isdigit(static_cast<unsigned char>(text_[i]))) {
        return false;
      }
      *value = *value * 10 + (text_[i] - '0');
    }
    text_.remove_prefix(count);
    return true;
  }
  // Consumes `c`, in either case, if it is next.
  bool Skip(char c) {
    if (text_.empty() ||
        absl::ascii_toupper(static_cast<unsigned char>(text_[0])) != c) {
      return false;
    }
    text_.remove_prefix(1);
    return true;
  }
  bool SkipDigits() {
    size_t count = 0;
    while (count < text_.size() &&
           absl::ascii_isdigit(static_cast<unsigned char>(text_[count]))) {
      ++count;
    }
    text_.remove_prefix(count);
    return count > 0;
  }
  bool done() const { return text_.empty(); }

 private:
  std::string_view text_;
};

}  // namespace

std::optional<int64_t> ParseIsoDateTime(std::string_view text) {
  FieldReader in(absl::StripAsciiWhitespace(text));
  int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
  int offset = 0;
  if (!in.Digits(4, &year) || !in.Skip('-') || !in.Digits(2, &month) ||
      !in.Skip('-') || !in.Digits(2, &day)) {
    return std::nullopt;
  }
  if (!in.done()) {
    if (!in.Skip('T') || !in.Digits(2, &hour) || !in.Skip(':') ||
        !in.Digits(2, &minute)) {
      return std::nullopt;
    }
    if (in.Skip(':')) {
      if (!in.Digits(2, &second)) return std::nullopt;
      if (in.Skip('.') && !in.SkipDigits()) return std::nullopt;
    }
    if (!in.Skip('Z') && !in.done()) {
      const bool positive = in.Skip('+');
      int offset_hours = 0, offset_minutes = 0;
      if ((!positive && !in.Skip('-')) || !in.Digits(2, &offset_hours)) {
        return std::nullopt;
      }
      in.Skip(':');
      if (!in.Digits(2, &offset_minutes) || offset_hours > 23 ||
          offset_minutes > 59) {
        return std::nullopt;
      }
      offset = (offset_hours * 60 + offset_minutes) * 60 * (positive ? 1 : -1);
    }
    if (!in.done()) return std::nullopt;
  }
  if (month < 1 || month > 12 || day < 1 || day > DaysInMonth(year, month) ||
      hour > 23 || minute > 59 || second > 59) {
    return std::nullopt;
  }
  return DaysFromCivil(year, month, day) * 86400 + hour * 3600 + minute * 60 +
         second - offset;
}

int64_t ToUnixSeconds(TimePoint time) {
  return std::chrono::floor<std::chrono::seconds>(time)
      .time_since_epoch()
      .count();
}

std::string FormatIsoDate(int64_t unix_seconds) {
  const int64_t days = FloorDivide(unix_seconds, 86400) + 719468;
  const int64_t era = FloorDivide(days, 146097);
  const int64_t doe = days - era * 146097;
  const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const int64_t mp = (5 * doy + 2) / 153;
  const int64_t day = doy - (153 * mp + 2) / 5 + 1;
  const int64_t month = mp < 10 ? mp + 3 : mp - 9;
  const int64_t year = yoe + era * 400 + (month <= 2 ? 1 : 0);
  return absl::StrFormat("%04d-%02d-%02d", year, month, day);
}

std::string FormatIsoDateTime(int64_t unix_seconds) {
  const int64_t second =
      unix_seconds - FloorDivide(unix_seconds, 86400) * 86400;
  return absl::StrFormat("%sT%02d:%02d:%02dZ", FormatIsoDate(unix_seconds),
                         second / 3600, second / 60 % 60, second % 60);
}

std::optional<nlohmann::json> ParseJson(std::string_view text) {
  nlohmann::json parsed =
      nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
  if (parsed.is_discarded()) return std::nullopt;
  return parsed;
}

std::string DumpJson(const nlohmann::json& value) {
  return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

}  // namespace featurehub::internal
