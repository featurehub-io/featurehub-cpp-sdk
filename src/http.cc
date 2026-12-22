#include "src/http.h"

#include <curl/curl.h>

#include <algorithm>
#include <optional>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "src/js.h"

namespace featurehub::internal {
namespace {

using Clock = std::chrono::steady_clock;

struct Transfer {
  HttpResponse response;
  const HttpClient::OnHeaders* on_headers;
  const HttpClient::OnData* on_data;
  bool stopped = false;
  bool started = false;  // the response's headers are complete
  Clock::time_point last_data;
};

size_t OnHeaderLine(char* data, size_t size, size_t count, void* user) {
  const size_t length = size * count;
  auto* const transfer = static_cast<Transfer*>(user);
  try {
    const std::string_view line =
        absl::StripAsciiWhitespace(std::string_view(data, length));
    HttpResponse& response = transfer->response;
    if (absl::StartsWithIgnoreCase(line, "http/")) {
      // A new response: an interim one (100) comes before the real one.
      response.headers.clear();
      const std::vector<std::string_view> parts =
          absl::StrSplit(line, ' ', absl::SkipEmpty());
      response.status = 0;
      if (parts.size() > 1) (void)absl::SimpleAtoi(parts[1], &response.status);
    } else if (line.empty()) {
      if (response.status >= 200 && !transfer->started) {
        transfer->started = true;
        transfer->last_data = Clock::now();
        if (*transfer->on_headers && !(*transfer->on_headers)(response)) {
          transfer->stopped = true;
          return 0;
        }
      }
    } else if (const size_t colon = line.find(':');
               colon != std::string_view::npos && !transfer->started) {
      response.headers[absl::AsciiStrToLower(line.substr(0, colon))] =
          std::string(absl::StripAsciiWhitespace(line.substr(colon + 1)));
    }
  } catch (...) {  // must not pass through libcurl
    return 0;
  }
  return length;
}

size_t OnBody(char* data, size_t size, size_t count, void* user) {
  const size_t length = size * count;
  auto* const transfer = static_cast<Transfer*>(user);
  try {
    transfer->last_data = Clock::now();
    if (!*transfer->on_data) {
      transfer->response.body.append(data, length);
    } else if (!(*transfer->on_data)(std::string_view(data, length))) {
      transfer->stopped = true;
      return 0;
    }
  } catch (...) {
    return 0;
  }
  return length;
}

struct EasyDeleter {
  void operator()(CURL* easy) const { curl_easy_cleanup(easy); }
};
struct ListDeleter {
  void operator()(curl_slist* list) const { curl_slist_free_all(list); }
};

}  // namespace

std::string HttpResponse::Header(const std::string& lowercase_name) const {
  const auto it = headers.find(lowercase_name);
  return it == headers.end() ? "" : it->second;
}

void CancelToken::Cancel() {
  const std::lock_guard<std::mutex> lock(mutex_);
  cancelled_ = true;
  if (waiting_ != nullptr) curl_multi_wakeup(static_cast<CURLM*>(waiting_));
}

void CancelToken::Reset() {
  const std::lock_guard<std::mutex> lock(mutex_);
  cancelled_ = false;
}

bool CancelToken::cancelled() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return cancelled_;
}

HttpClient::HttpClient() {
  static std::once_flag once;
  std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
  multi_ = curl_multi_init();
}

HttpClient::~HttpClient() {
  if (multi_ != nullptr) curl_multi_cleanup(static_cast<CURLM*>(multi_));
}

HttpResponse HttpClient::Perform(const HttpRequest& request,
                                 CancelToken* cancel,
                                 const OnHeaders& on_headers,
                                 const OnData& on_data) {
  Transfer transfer;
  transfer.on_headers = &on_headers;
  transfer.on_data = &on_data;
  HttpResponse& response = transfer.response;

  auto* const multi = static_cast<CURLM*>(multi_);
  const std::unique_ptr<CURL, EasyDeleter> easy(curl_easy_init());
  if (multi == nullptr || easy == nullptr) {
    response.error = "libcurl could not start";
    return std::move(response);
  }
  CURL* const curl = easy.get();
  char error[CURL_ERROR_SIZE] = "";

  std::unique_ptr<curl_slist, ListDeleter> headers;
  const auto add_header = [&headers](const std::string& line) {
    curl_slist* const list = curl_slist_append(headers.get(), line.c_str());
    if (list != nullptr) {
      (void)headers.release();
      headers.reset(list);
    }
  };
  for (const auto& [name, value] : request.headers) {
    // libcurl sends a header without a value only if it ends with a ";".
    add_header(value.empty() ? absl::StrCat(name, ";")
                             : absl::StrCat(name, ": ", value));
  }

  curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
#if LIBCURL_VERSION_NUM >= 0x075500
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
  curl_easy_setopt(curl, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
  curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, OnHeaderLine);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &transfer);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, OnBody);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &transfer);
  if (!on_data) curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  if (request.method != "GET") {
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, request.method.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                     static_cast<long>(request.body.size()));
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.c_str());
  }
  if (!request.proxy.empty()) {
    curl_easy_setopt(curl, CURLOPT_PROXY, request.proxy.c_str());
  }
  if (request.configure_curl) request.configure_curl(curl);
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.get());

  const Clock::time_point start = Clock::now();
  if (cancel != nullptr) {
    const std::lock_guard<std::mutex> lock(cancel->mutex_);
    cancel->waiting_ = multi;
  }
  curl_multi_add_handle(multi, curl);

  using End = HttpResponse::End;
  std::optional<End> end;
  while (!end) {
    if (cancel != nullptr && cancel->cancelled()) {
      end = End::kCancelled;
      break;
    }
    int running = 0;
    const CURLMcode code = curl_multi_perform(multi, &running);
    int remaining = 0;
    while (const CURLMsg* message = curl_multi_info_read(multi, &remaining)) {
      if (message->msg != CURLMSG_DONE) continue;
      const CURLcode result = message->data.result;
      if (transfer.stopped) {
        end = End::kStopped;
      } else if (result == CURLE_OK) {
        end = End::kComplete;
      } else {
        end = result == CURLE_OPERATION_TIMEDOUT ? End::kTimedOut
                                                 : End::kFailed;
        response.error =
            error[0] != '\0' ? error : curl_easy_strerror(result);
      }
    }
    if (end) break;
    if (code != CURLM_OK) {
      response.error = curl_multi_strerror(code);
      end = End::kFailed;
      break;
    }

    // Wait for data, the nearest deadline, or to be woken by Cancel.
    Clock::time_point deadline = Clock::time_point::max();
    const auto limit = [&deadline](Clock::time_point from,
                                   std::chrono::milliseconds timeout) {
      if (timeout.count() > 0) deadline = std::min(deadline, from + timeout);
    };
    limit(start, request.total_timeout);
    if (transfer.started) {
      limit(transfer.last_data, request.idle_timeout);
    } else {
      limit(start, request.headers_timeout);
    }
    int wait_ms = 60 * 1000;
    if (deadline != Clock::time_point::max()) {
      const auto left = std::chrono::ceil<std::chrono::milliseconds>(
          deadline - Clock::now());
      if (left.count() <= 0) {
        response.error = "timed out";
        end = End::kTimedOut;
        break;
      }
      wait_ms = static_cast<int>(std::min<int64_t>(left.count(), wait_ms));
    }
    curl_multi_poll(multi, nullptr, 0, wait_ms, nullptr);
  }

  if (cancel != nullptr) {
    const std::lock_guard<std::mutex> lock(cancel->mutex_);
    cancel->waiting_ = nullptr;
  }
  curl_multi_remove_handle(multi, curl);
  response.end = *end;
  return std::move(response);
}

std::string EdgeUrl(const std::string& edge_url, const std::string& path,
                    const Headers& parameters) {
  std::string_view base = edge_url;
  std::vector<std::string> query;
  if (const size_t mark = base.find('?'); mark != std::string_view::npos) {
    for (const std::string_view part :
         absl::StrSplit(base.substr(mark + 1), '&', absl::SkipEmpty())) {
      const std::string_view name = part.substr(0, part.find('='));
      if (name != "apiKey" && name != "contextSha" && name != "sdk_version" &&
          name != "xfeaturehub") {
        query.emplace_back(part);
      }
    }
    base = base.substr(0, mark);
  }
  while (absl::EndsWith(base, "/")) base.remove_suffix(1);
  for (const auto& [name, value] : parameters) {
    query.push_back(absl::StrCat(name, "=", EncodeUriComponent(value)));
  }
  return absl::StrCat(base, path, query.empty() ? "" : "?",
                      absl::StrJoin(query, "&"));
}

Headers ExtraHeaders(const std::map<std::string, std::string>& headers) {
  Headers extra;
  for (const auto& [name, value] : headers) {
    if (!absl::EqualsIgnoreCase(name, "x-featurehub") &&
        !absl::EqualsIgnoreCase(name, "if-none-match") &&
        !absl::EqualsIgnoreCase(name, "last-event-id")) {
      extra.emplace_back(name, value);
    }
  }
  return extra;
}

}  // namespace featurehub::internal
