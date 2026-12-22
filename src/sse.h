#ifndef FEATUREHUB_SRC_SSE_H_
#define FEATUREHUB_SRC_SSE_H_

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace featurehub::internal {

struct SseEvent {
  std::string name;
  std::string data;
  // An event without a data line is not one, but its id still counts.
  bool has_data = false;
  std::optional<std::string> id;  // if the event has an id: field
};

// Reads a text/event-stream, given in pieces of any size.
class SseParser {
 public:
  // Returns false to stop reading.
  using OnEvent = std::function<bool(const SseEvent&)>;
  using OnRetry = std::function<void(std::chrono::milliseconds)>;

  SseParser(OnEvent on_event, OnRetry on_retry)
      : on_event_(std::move(on_event)), on_retry_(std::move(on_retry)) {}

  // False once on_event has returned false.
  bool Feed(std::string_view data);

 private:
  bool Line();

  OnEvent on_event_;
  OnRetry on_retry_;
  std::string line_;
  bool after_cr_ = false;
  bool first_line_ = true;
  SseEvent event_;
};

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_SSE_H_
