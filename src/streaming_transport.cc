#include "src/streaming_transport.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <utility>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "src/http.h"
#include "src/js.h"
#include "src/limits.h"
#include "src/sse.h"
#include "src/thread_util.h"

namespace featurehub::internal {

using std::chrono::milliseconds;
using Clock = std::chrono::steady_clock;

class StreamingTransport::Worker {
 public:
  explicit Worker(TransportTarget target)
      : target_(std::move(target)), random_(std::random_device{}()) {}

  void Run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!closed_ && !dead_) {
      const SourceContext context = target_.repository->CurrentContext();
      connected_generation_ = context.generation;
      reconnect_now_ = false;
      cancel_.Reset();
      lock.unlock();
      const std::optional<milliseconds> delay = Connect(context);
      lock.lock();
      if (!delay) {
        dead_ = true;
        break;
      }
      wake_.wait_until(lock, Clock::now() + *delay,
                       [this] { return closed_ || reconnect_now_; });
    }
  }

  void ContextChanged() {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (connected_generation_ ==
        target_.repository->CurrentContext().generation) {
      return;
    }
    reconnect_now_ = true;
    cancel_.Cancel();
    wake_.notify_all();
  }

  void Close() {
    const std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    cancel_.Cancel();
    wake_.notify_all();
  }

 private:
  // What a connection's events said, for judging how it ended.
  struct Connection {
    uint64_t generation;
    bool bye = false;
    bool works = false;  // it delivered an event that shows Edge is there
    bool stop = false;   // for good
  };

  // Makes a connection and follows it until it ends. Returns how long to wait
  // before the next, or nullopt to stop for good.
  std::optional<milliseconds> Connect(const SourceContext& context) {
    if (event_id_generation_ != context.generation) {
      // The id was for another context's features: with it, Edge would say
      // there is nothing new.
      // Nor is one kept until there is a full set for this one.
      event_id_.clear();
      lost_event_ = true;
      event_id_generation_ = context.generation;
    }
    HttpRequest request;
    request.url =
        EdgeUrl(target_.edge_url, absl::StrCat("/features/", target_.api_key),
                {{"contextSha", context.sha}, {"sdk_version", "2"}});
    request.headers = ExtraHeaders(target_.headers);
    request.headers.emplace_back("Accept", "text/event-stream");
    if (!context.header.empty()) {
      request.headers.emplace_back("x-featurehub", context.header);
    }
    if (!event_id_.empty()) {
      request.headers.emplace_back("Last-Event-ID", event_id_);
    }
    request.headers_timeout = target_.connect_timeout;
    request.idle_timeout = target_.read_timeout;
    request.proxy = target_.proxy;
    request.configure_curl = target_.configure_curl;

    Connection connection{context.generation};
    bool opened = false;
    std::string content_type;
    SseParser parser(
        [&](const SseEvent& event) { return OnEvent(event, &connection); },
        [this](milliseconds delay) {
          server_delay_ = std::max(
              delay, milliseconds(Limits::Get().min_server_retry_ms.load()));
        });
    const Clock::time_point start = Clock::now();
    const HttpResponse response = http_.Perform(
        request, &cancel_,
        [&](const HttpResponse& head) {
          content_type = absl::AsciiStrToLower(head.Header("content-type"));
          // Another type is something in front of Edge answering for it.
          opened = head.status == 200 &&
                   (content_type.empty() ||
                    absl::StartsWith(content_type, "text/event-stream"));
          return opened;
        },
        [&parser](std::string_view data) { return parser.Feed(data); });

    if (connection.stop) return std::nullopt;
    if (response.end == HttpResponse::End::kCancelled ||
        Superseded(context.generation)) {
      return milliseconds(0);
    }

    // Edge never ends a connection early, so whatever such a one delivered,
    // it does not show that Edge is there. A cache may be replaying it.
    const bool short_connection =
        Clock::now() - start <
        milliseconds(Limits::Get().short_connection_ms.load());
    if (opened) CountShortConnections(short_connection);
    if (connection.works && !short_connection) failures_ = 0;
    if (connection.bye && !short_connection) return Delay(NetworkDelay(), 1);

    ++failures_;
    const int status = response.status;
    const bool status_failed = status != 0 && status != 200;
    if (status_failed && !ShouldRetry(status)) {
      return Stop(context.generation, absl::StrCat(
          status >= 400 && status < 500
              ? "FeatureHub rejected the API key (HTTP "
              : "streaming got a status that is not retried (HTTP ",
          status, ")"));
    }
    const std::string reason =
        status_failed ? absl::StrCat("HTTP ", status)
        : status == 200 && !opened
            ? "the response is not an event stream"
        : response.error.empty() ? "the stream ended"
                                 : response.error;
    if (target_.reconnect_policy.max_attempts &&
        failures_ >= *target_.reconnect_policy.max_attempts) {
      return Stop(context.generation,
                  absl::StrCat("streaming gave up after ", failures_,
                               " failed attempts: ", reason));
    }
    const milliseconds delay =
        Delay(status_failed ? target_.reconnect_policy.status_delay
                            : NetworkDelay(),
              failures_);
    target_.log(LogLevel::kInfo, absl::StrCat("streaming: ", reason,
                                              "; reconnecting in ",
                                              delay.count(), "ms"));
    target_.repository->NotifyBye(context.generation);
    return delay;
  }

  bool Superseded(uint64_t generation) const {
    return target_.repository->CurrentContext().generation != generation;
  }

  // For good, unless the connection was for an earlier context: the new one's
  // finds out for itself.
  std::optional<milliseconds> Stop(uint64_t generation, std::string message) {
    if (target_.repository->NotifyFailure(std::move(message), generation) ==
        NotifyResult::kSuperseded) {
      return milliseconds(0);
    }
    return std::nullopt;
  }

  bool ShouldRetry(int status) const {
    const auto& should_retry = target_.reconnect_policy.should_retry_status;
    return should_retry ? should_retry(status) : status < 400 || status >= 500;
  }

  milliseconds NetworkDelay() const {
    return server_delay_.value_or(*target_.reconnect_policy.network_delay);
  }

  // The wait after the `attempt`th failure in a row.
  milliseconds Delay(milliseconds base, int attempt) {
    const ReconnectPolicy& policy = target_.reconnect_policy;
    const double grown = static_cast<double>(base.count()) *
                         std::pow(*policy.multiplier, attempt - 1);
    const double capped =
        std::min(grown, static_cast<double>(policy.max_delay->count()));
    const double cut =
        policy.jitter * std::uniform_real_distribution<double>(0, 1)(random_);
    return std::max(
        milliseconds(static_cast<int64_t>(capped * (1 - cut))),
        milliseconds(Limits::Get().min_reconnect_delay_ms.load()));
  }

  void CountShortConnections(bool short_connection) {
    if (!short_connection) {
      short_connections_ = 0;
    } else if (++short_connections_ == 3) {
      target_.log(LogLevel::kWarning,
                  "something in front of FeatureHub is ending its event "
                  "streams early. A cache or CDN must not store them");
    }
  }

  // Returns false to end the connection.
  bool OnEvent(const SseEvent& event, Connection* connection) {
    FeatureRepository& repository = *target_.repository;
    const std::string& name = event.name;
    const auto data = [&event] {
      return ParseJson(event.data).value_or(nlohmann::json());
    };
    // Not received: a feature that is not valid is, and is only skipped.
    const auto lost = [](const nlohmann::json& payload, NotifyResult result) {
      return !payload.is_object() || result == NotifyResult::kSuperseded;
    };
    bool more = true;
    bool readable = true;
    bool full_set = false;
    if (!event.has_data) {
      // Nothing but its id, below.
    } else if (name == "features") {
      const NotifyResult result = repository.NotifyFeatures(
          data(), FeatureSource::kFeatureHub, connection->generation);
      readable = full_set = result == NotifyResult::kApplied;
      connection->works = true;
    } else if (name == "feature") {
      const nlohmann::json feature = data();
      readable = !lost(
          feature, repository.NotifyFeature(feature, connection->generation));
      connection->works = true;
    } else if (name == "delete_feature") {
      const nlohmann::json feature = data();
      readable = !lost(feature, repository.NotifyDeleteFeature(
                                    feature, connection->generation));
      connection->works = true;
    } else if (name == "ack") {
      // A heartbeat is one too. Its data is not an object.
      connection->works = true;
    } else if (name == "bye") {
      connection->works = true;
      connection->bye = true;
      repository.NotifyBye(connection->generation);
      more = false;
    } else if (name == "config") {
      connection->works = true;
      const nlohmann::json config = data();
      if (config.is_object() && config.contains("edge.stale")) {
        connection->stop =
            repository.MarkEnvironmentStale(connection->generation) !=
            NotifyResult::kSuperseded;
        more = false;
      }
    } else if (name == "failure") {
      connection->stop =
          repository.NotifyFailure("FeatureHub ended the stream with a failure",
                                   connection->generation) !=
          NotifyResult::kSuperseded;
      more = false;
    }

    // Without an event that could not be read, a later id would tell Edge we
    // have its change. Keep none until there is a full set.
    if (full_set) lost_event_ = false;
    if (!readable) lost_event_ = true;
    if (lost_event_) {
      event_id_.clear();
    } else if (event.id) {
      event_id_ = *event.id;
    }
    return more;
  }

  const TransportTarget target_;
  // Used by the worker's thread alone:
  HttpClient http_;
  std::mt19937_64 random_;
  std::string event_id_;
  uint64_t event_id_generation_ = 0;
  bool lost_event_ = false;
  std::optional<milliseconds> server_delay_;
  int failures_ = 0;
  int short_connections_ = 0;

  CancelToken cancel_;
  std::mutex mutex_;
  std::condition_variable wake_;
  bool closed_ = false;
  bool dead_ = false;  // stopped for good
  bool reconnect_now_ = false;
  std::optional<uint64_t> connected_generation_;
};

StreamingTransport::StreamingTransport(TransportTarget target)
    : worker_(std::make_shared<Worker>(std::move(target))) {}

StreamingTransport::~StreamingTransport() { StreamingTransport::Close(); }

void StreamingTransport::Start() {
  thread_ = std::thread([worker = worker_] { worker->Run(); });
}

void StreamingTransport::ContextChanged() { worker_->ContextChanged(); }

void StreamingTransport::Close() {
  worker_->Close();
  JoinOrDetach(thread_);
}

}  // namespace featurehub::internal
