#include "src/polling_transport.h"

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "absl/strings/str_cat.h"
#include "src/http.h"
#include "src/js.h"
#include "src/repository_impl.h"

namespace featurehub::internal {

using std::chrono::milliseconds;
using Clock = std::chrono::steady_clock;

class PollingTransport::Worker {
 public:
  explicit Worker(TransportTarget target)
      : target_(std::move(target)), interval_(target_.poll_interval) {}

  void Run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!closed_) {
      if (wanted_ && !dead_) {
        wanted_ = false;
        Request(lock);
      } else if (next_poll_ && !dead_) {
        if (wake_.wait_until(lock, *next_poll_) == std::cv_status::timeout &&
            next_poll_ && Clock::now() >= *next_poll_) {
          if (target_.mode == ConnectMode::kPassivePolling &&
              target_.repository->impl().waiting == 0) {
            next_poll_.reset();  // the next one to read a flag asks
          } else {
            wanted_ = true;
          }
        }
      } else {
        wake_.wait(lock);
      }
    }
  }

  void ContextChanged() {
    const std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t current = target_.repository->CurrentContext().generation;
    if (dead_ || wanted_ || (in_flight_ && in_flight_generation_ == current) ||
        succeeded_generation_ == current) {
      return;
    }
    FeatureRepository::Impl& repository = target_.repository->impl();
    if (failed_generation_ == current &&
        repository.failed_polls > repository.failed_polls_when_asked) {
      return;  // it failed while the caller was waiting to ask for it
    }
    repository.TryAgain();
    wanted_ = true;
    if (in_flight_) cancel_.Cancel();  // for a context no longer wanted
    wake_.notify_all();
  }

  void RefreshIfStale(milliseconds max_wait) {
    std::unique_lock<std::mutex> lock(mutex_);
    // Before the first request has finished there may be features from a store;
    // they are used without waiting for it.
    if (target_.mode != ConnectMode::kPassivePolling ||
        target_.poll_interval.count() == 0 || dead_ || closed_ ||
        !finished_at_) {
      return;
    }
    if (!in_flight_ && !wanted_) {
      // A failure counts too, or every resolution would try again.
      if (Clock::now() - *finished_at_ < interval_) return;
      wanted_ = true;
      wake_.notify_all();
    }
    const uint64_t target = finished_count_ + 1;
    wake_.wait_until(lock, Clock::now() + max_wait, [this, target] {
      return finished_count_ >= target || dead_ || closed_;
    });
  }

  void Close() {
    const std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    cancel_.Cancel();
    wake_.notify_all();
  }

 private:
  enum class Outcome { kDone, kFailed, kSuperseded, kStopped };

  // Makes a request with the lock released. It has finished before listeners
  // are told what it brought: one may read a flag, which waits for it.
  void Request(std::unique_lock<std::mutex>& lock) {
    {
      const FeatureRepository::Impl::Deferral deferral(
          target_.repository->impl());
      MakeRequest(lock);
      lock.unlock();
    }
    lock.lock();
  }

  void MakeRequest(std::unique_lock<std::mutex>& lock) {
    const SourceContext context = target_.repository->CurrentContext();
    in_flight_ = true;
    in_flight_generation_ = context.generation;
    next_poll_.reset();
    cancel_.Reset();
    lock.unlock();

    std::optional<milliseconds> server_interval = interval_;
    const Outcome outcome = Poll(context, &server_interval);

    lock.lock();
    in_flight_ = false;
    if (outcome == Outcome::kSuperseded) {
      // The new context's request follows, unless it is not wanted after all.
      wake_.notify_all();
      return;
    }
    if (outcome == Outcome::kDone) {
      succeeded_generation_ = context.generation;
      interval_ = server_interval.value_or(target_.poll_interval);
    }
    if (outcome == Outcome::kFailed) {
      failed_generation_ = context.generation;
      ++target_.repository->impl().failed_polls;
      if (target_.poll_interval.count() == 0) {
        target_.repository->impl().GiveUp(context.generation);
      }
    }
    if (outcome == Outcome::kStopped) dead_ = true;
    // Measured from when the poll finished, so a slow server is not polled
    // more often than the interval.
    finished_at_ = Clock::now();
    ++finished_count_;
    // An interval of 0 is to poll once. When polling passively, whoever waits
    // for features that could not be fetched asks again.
    if ((target_.mode == ConnectMode::kActivePolling ||
         outcome == Outcome::kFailed) &&
        target_.poll_interval.count() > 0) {
      next_poll_ = *finished_at_ + interval_;
    }
    wake_.notify_all();
  }

  // Sets `interval` to the one the server asks for, or nullopt if it does not.
  Outcome Poll(const SourceContext& context,
               std::optional<milliseconds>* interval) {
    if (etag_generation_ != context.generation) {
      // The ETag was for another context's features.
      etag_.clear();
      etag_generation_ = context.generation;
    }
    HttpRequest request;
    request.url = EdgeUrl(target_.edge_url, "/features",
                          {{"apiKey", target_.api_key},
                           {"contextSha", context.sha},
                           {"sdk_version", "2"}});
    request.headers = ExtraHeaders(target_.headers);
    if (!context.header.empty()) {
      request.headers.emplace_back("x-featurehub", context.header);
    }
    if (!etag_.empty()) request.headers.emplace_back("If-None-Match", etag_);
    request.total_timeout = target_.request_timeout;
    request.proxy = target_.proxy;
    request.configure_curl = target_.configure_curl;

    const HttpResponse response = http_.Perform(request, &cancel_);
    if (response.end == HttpResponse::End::kCancelled) {
      return Outcome::kSuperseded;
    }
    if (response.end != HttpResponse::End::kComplete) {
      return Failed(absl::StrCat("polling failed: ", response.error));
    }
    const int status = response.status;
    if (status == 304 && !etag_.empty()) return Outcome::kDone;
    if (status == 200 || status == 236) {
      const Outcome outcome = Load(context, response, interval);
      if (status == 200 || outcome != Outcome::kDone) return outcome;
      return Stopped(
          target_.repository->MarkEnvironmentStale(context.generation));
    }
    if (status >= 400 && status < 500) {
      return Stopped(target_.repository->NotifyFailure(
          absl::StrCat("FeatureHub rejected the API key (HTTP ", status, ")"),
          context.generation));
    }
    return Failed(absl::StrCat("polling failed: HTTP ", status));
  }

  // Unless it was for an earlier context: the new one's request finds out for
  // itself.
  static Outcome Stopped(NotifyResult result) {
    return result == NotifyResult::kSuperseded ? Outcome::kSuperseded
                                               : Outcome::kStopped;
  }

  Outcome Failed(const std::string& message) const {
    target_.log(LogLevel::kWarning, message);
    return Outcome::kFailed;
  }

  // The body is a list of environments, each with its features: together they
  // are one full set.
  Outcome Load(const SourceContext& context, const HttpResponse& response,
               std::optional<milliseconds>* interval) {
    const auto body = ParseJson(response.body);
    if (!body || !body->is_array()) {
      return Failed("polling failed: the response is not a list");
    }
    nlohmann::json features = nlohmann::json::array();
    std::optional<milliseconds> server_interval;
    const int64_t minimum = target_.test_polling ? 1 : 5;
    for (const nlohmann::json& environment : *body) {
      if (environment.is_null()) continue;
      if (!environment.is_object()) {
        return Failed("polling failed: the response is not from FeatureHub");
      }
      if (const auto it = environment.find("features");
          it != environment.end() && !it->is_null()) {
        if (!it->is_array()) {
          return Failed("polling failed: the features are not a list");
        }
        features.insert(features.end(), it->begin(), it->end());
      }
      if (const auto it = environment.find("pollInterval");
          it != environment.end() && it->is_number_integer()) {
        const auto seconds = it->get<int64_t>();
        // More than a year is not a real setting, and would overflow.
        if (seconds >= minimum && seconds <= 366 * 24 * 60 * 60) {
          const milliseconds wanted = std::chrono::seconds(seconds);
          if (!server_interval || wanted < *server_interval) {
            server_interval = wanted;
          }
        }
      }
    }
    if (target_.repository->NotifyFeatures(
            features, FeatureSource::kFeatureHub, context.generation) ==
        NotifyResult::kSuperseded) {
      return Outcome::kSuperseded;
    }
    etag_ = response.Header("etag");
    *interval = server_interval;
    return Outcome::kDone;
  }

  const TransportTarget target_;
  // Used by the worker's thread alone:
  HttpClient http_;
  std::string etag_;
  uint64_t etag_generation_ = 0;

  CancelToken cancel_;
  std::mutex mutex_;
  std::condition_variable wake_;
  bool closed_ = false;
  bool dead_ = false;    // stopped for good
  bool wanted_ = true;   // a request is to be made
  bool in_flight_ = false;
  uint64_t in_flight_generation_ = 0;
  std::optional<uint64_t> succeeded_generation_;
  std::optional<uint64_t> failed_generation_;
  std::optional<Clock::time_point> finished_at_;
  uint64_t finished_count_ = 0;
  std::optional<Clock::time_point> next_poll_;
  milliseconds interval_;
};

PollingTransport::PollingTransport(TransportTarget target)
    : worker_(std::make_shared<Worker>(std::move(target))) {}

PollingTransport::~PollingTransport() { PollingTransport::Close(); }

void PollingTransport::Start() {
  thread_.Start([worker = worker_] { worker->Run(); });
}

void PollingTransport::ContextChanged() { worker_->ContextChanged(); }

void PollingTransport::RefreshIfStale(milliseconds max_wait) {
  worker_->RefreshIfStale(max_wait);
}

void PollingTransport::Close() {
  worker_->Close();
  thread_.Stop();
}

}  // namespace featurehub::internal
