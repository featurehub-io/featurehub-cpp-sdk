#include "src/http.h"

#include <curl/curl.h>

#include <algorithm>
#include <cstdlib>
#include <optional>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"
#include "src/js.h"

namespace featurehub::internal {
namespace {

using Clock = std::chrono::steady_clock;

bool HasEnvironment(const char* name) {
  const char* const value = std::getenv(name);
  return value != nullptr && *value != '\0';
}

// The path and query to send if libcurl would change them, or "". Newer
// versions make the escapes in a path uppercase (%7e as %7E).
std::string TargetToKeep(const HttpRequest& request) {
  const std::string& url = request.url;
  const size_t scheme = url.find("://");
  if (scheme == std::string::npos) return "";
  const size_t path = url.find_first_of("/?", scheme + 3);
  if (path == std::string::npos || url[path] != '/') return "";
  const size_t end = std::min(url.find('?', path), url.size());
  bool changes = false;
  for (size_t i = path; i + 2 < end; ++i) {
    if (url[i] == '%' && (absl::ascii_islower(url[i + 1]) ||
                          absl::ascii_islower(url[i + 2]))) {
      changes = true;
    }
  }
  if (!changes) return "";
  // For http, a proxy has to be sent the whole URL, and only libcurl knows
  // whether it will use one. The path it sends then means the same.
  const bool may_use_proxy =
      !request.proxy.empty() || request.configure_curl ||
      HasEnvironment("http_proxy") || HasEnvironment("all_proxy") ||
      HasEnvironment("ALL_PROXY");
  if (!absl::StartsWithIgnoreCase(url, "https:") && may_use_proxy) return "";
  return url.substr(path);
}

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

int HexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  c = absl::ascii_tolower(static_cast<unsigned char>(c));
  return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// Whether there is a % and two hex digits at `at`.
bool IsEscape(std::string_view text, size_t at) {
  return text[at] == '%' && at + 2 < text.size() &&
         HexDigit(text[at + 1]) >= 0 && HexDigit(text[at + 2]) >= 0;
}

// Whether a part of a query is one of the SDK's parameters, its name escaped or
// not.
bool IsSdkParameter(std::string_view part) {
  const std::string_view written = part.substr(0, part.find('='));
  std::string name;
  for (size_t i = 0; i < written.size(); ++i) {
    if (IsEscape(written, i)) {
      name.push_back(static_cast<char>(HexDigit(written[i + 1]) * 16 +
                                       HexDigit(written[i + 2])));
      i += 2;
    } else {
      name.push_back(written[i]);  // no SDK name has a "+", a space or a "%"
    }
  }
  return name == "apiKey" || name == "contextSha" || name == "sdk_version" ||
         name == "xfeaturehub";
}

// An Edge URL's own query: tabs and line breaks removed, characters a query
// cannot have escaped, and the rest as it is, escapes included.
std::string HostQuery(std::string_view given) {
  const std::string query =
      absl::StrReplaceAll(given, {{"\t", ""}, {"\n", ""}, {"\r", ""}});
  std::string result;
  for (size_t i = 0; i < query.size(); ++i) {
    const char c = query[i];
    if (absl::ascii_isalnum(static_cast<unsigned char>(c)) ||
        absl::StrContains("-._~!$()*+,;=:@/?&", c) || IsEscape(query, i)) {
      result.push_back(c);
    } else {
      absl::StrAppend(&result, "%",
                      absl::AsciiStrToUpper(absl::StrCat(absl::Hex(
                          static_cast<unsigned char>(c), absl::kZeroPad2))));
    }
  }
  return result;
}

// An Edge URL's base without the "/"s at its end, or the "/features" it may be
// given with.
std::string_view TrimBase(std::string_view base) {
  const auto trim_slashes = [&base] {
    while (absl::EndsWith(base, "/")) base.remove_suffix(1);
  };
  trim_slashes();
  // Not a server called "features".
  const size_t scheme = base.find("://");
  const size_t path =
      base.find('/', scheme == std::string_view::npos ? 0 : scheme + 3);
  if (path != std::string_view::npos &&
      absl::EndsWith(base.substr(path), "/features")) {
    base.remove_suffix(std::string_view("/features").size());
    trim_slashes();
  }
  return base;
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
  curl_easy_setopt(curl, CURLOPT_PATH_AS_IS, 1L);
  if (const std::string target = TargetToKeep(request); !target.empty()) {
    curl_easy_setopt(curl, CURLOPT_REQUEST_TARGET, target.c_str());
  }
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
  base = base.substr(0, base.find('#'));
  std::vector<std::string> query;
  if (const size_t mark = base.find('?'); mark != std::string_view::npos) {
    const std::string host_query = HostQuery(base.substr(mark + 1));
    for (const std::string_view part :
         absl::StrSplit(host_query, '&', absl::SkipEmpty())) {
      if (!IsSdkParameter(part)) query.emplace_back(part);
    }
    base = base.substr(0, mark);
  }
  base = TrimBase(base);
  for (const auto& [name, value] : parameters) {
    query.push_back(absl::StrCat(
        name, "=",
        absl::StrReplaceAll(EncodeUriComponent(value), {{"'", "%27"}})));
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
