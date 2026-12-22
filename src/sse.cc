#include "src/sse.h"

#include <algorithm>
#include <cstdint>

#include "absl/strings/ascii.h"
#include "absl/strings/numbers.h"
#include "absl/strings/strip.h"

namespace featurehub::internal {

bool SseParser::Feed(std::string_view data) {
  while (!data.empty()) {
    if (after_cr_) {  // a line can end with \r, \n or \r\n
      after_cr_ = false;
      if (data[0] == '\n') {
        data.remove_prefix(1);
        continue;
      }
    }
    const size_t end = data.find_first_of("\r\n");
    line_.append(data.substr(0, end));
    if (end == std::string_view::npos) break;
    after_cr_ = data[end] == '\r';
    data.remove_prefix(end + 1);
    const bool more = Line();
    line_.clear();
    if (!more) return false;
  }
  return true;
}

bool SseParser::Line() {
  std::string_view line = line_;
  if (first_line_) absl::ConsumePrefix(&line, "\xEF\xBB\xBF");
  first_line_ = false;

  if (line.empty()) {
    if (event_.name.empty() && !event_.has_data && !event_.id) return true;
    const SseEvent event = std::move(event_);
    event_ = SseEvent();
    return on_event_(event);
  }

  const size_t colon = line.find(':');
  const std::string_view field = line.substr(0, colon);
  std::string_view value;
  if (colon != std::string_view::npos) {
    value = line.substr(colon + 1);
    absl::ConsumePrefix(&value, " ");
  }
  if (field == "event") {
    event_.name = std::string(value);
  } else if (field == "data") {
    if (event_.has_data) event_.data.push_back('\n');
    event_.data.append(value);
    event_.has_data = true;
  } else if (field == "id") {
    if (value.find('\0') == std::string_view::npos) {
      event_.id = std::string(value);
    }
  } else if (field == "retry") {
    int64_t delay = 0;
    if (!value.empty() &&
        std::all_of(value.begin(), value.end(),
                    [](unsigned char c) { return absl::ascii_isdigit(c); }) &&
        absl::SimpleAtoi(value, &delay)) {
      on_retry_(std::chrono::milliseconds(
          std::min<int64_t>(delay, int64_t{24} * 60 * 60 * 1000)));
    }
  }
  return true;
}

}  // namespace featurehub::internal
