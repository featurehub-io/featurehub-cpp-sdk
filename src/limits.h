#ifndef FEATUREHUB_SRC_LIMITS_H_
#define FEATUREHUB_SRC_LIMITS_H_

#include <atomic>
#include <chrono>
#include <cstdint>

// Limits that protect servers. Only the SDK's own tests may change them: they
// are not configuration, and this header is not installed.
namespace featurehub::internal {

struct Limits {
  // The shortest poll interval, other than 0.
  std::atomic<int64_t> min_poll_interval_ms{5000};
  // A stream that ends sooner than this did not end normally.
  std::atomic<int64_t> short_connection_ms{10000};
  // The shortest wait before reconnecting, and the shortest "retry:" a server
  // can ask for.
  std::atomic<int64_t> min_reconnect_delay_ms{100};
  std::atomic<int64_t> min_server_retry_ms{1000};

  static Limits& Get() {
    static Limits limits;
    return limits;
  }
};

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_LIMITS_H_
