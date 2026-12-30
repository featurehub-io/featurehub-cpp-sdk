#ifndef FEATUREHUB_SRC_HTTP_H_
#define FEATUREHUB_SRC_HTTP_H_

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace featurehub::internal {

using Headers = std::vector<std::pair<std::string, std::string>>;

struct HttpRequest {
  std::string method = "GET";
  std::string url;
  Headers headers;
  std::string body;
  std::string proxy;
  std::function<void(void*)> configure_curl;
  // 0 is no limit:
  std::chrono::milliseconds total_timeout{0};
  std::chrono::milliseconds headers_timeout{0};  // until the response starts
  std::chrono::milliseconds idle_timeout{0};     // then, without any data
};

struct HttpResponse {
  enum class End { kComplete, kFailed, kTimedOut, kCancelled, kStopped };
  End end = End::kFailed;
  int status = 0;  // 0 if there was no response
  std::map<std::string, std::string> headers;  // by lowercase name
  std::string body;                            // unless on_data took it
  std::string error;

  std::string Header(const std::string& lowercase_name) const;
};

// Ends a request from another thread.
class CancelToken {
 public:
  void Cancel();
  void Reset();
  bool cancelled() const;

 private:
  friend class HttpClient;
  mutable std::mutex mutex_;
  bool cancelled_ = false;
  void* waiting_ = nullptr;  // the CURLM to wake
};

// Makes requests, one at a time, keeping connections open between them. Not
// thread safe.
class HttpClient {
 public:
  // They return false to stop the transfer.
  using OnHeaders = std::function<bool(const HttpResponse&)>;
  using OnData = std::function<bool(std::string_view)>;

  HttpClient();
  ~HttpClient();
  HttpClient(const HttpClient&) = delete;
  HttpClient& operator=(const HttpClient&) = delete;

  HttpResponse Perform(const HttpRequest& request, CancelToken* cancel = nullptr,
                       const OnHeaders& on_headers = nullptr,
                       const OnData& on_data = nullptr);

 private:
  void* multi_;
};

// FeatureHub Edge's URL followed by `path`, then the query the URL itself had
// (as it is, but without the SDKs' own parameters), then `parameters`. Caches
// in front of FeatureHub key on it, so every SDK builds exactly the same one.
std::string EdgeUrl(const std::string& edge_url, const std::string& path,
                    const Headers& parameters);

// The application's headers, less those that are the SDK's own.
Headers ExtraHeaders(const std::map<std::string, std::string>& headers);

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_HTTP_H_
