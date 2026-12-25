#include "featurehub/memcache_store.h"

#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "src/shared_store.h"

namespace featurehub {
namespace {

using internal::SharedBackend;
using internal::Stored;
using Clock = std::chrono::steady_clock;

// Memcached's largest possible item is 1 GB.
constexpr size_t kLargestItem = size_t{1} << 30;

// A connection that speaks Memcache's text protocol. Each request has until its
// deadline to finish.
class Connection {
 public:
  ~Connection() { Close(); }

  bool open() const { return socket_ >= 0; }
  void Close() {
    if (open()) ::close(socket_);
    socket_ = -1;
    received_.clear();
  }
  void SetDeadline(Clock::time_point deadline) { deadline_ = deadline; }

  absl::Status Open(const std::string& host, int port) {
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses = nullptr;
    if (const int error = ::getaddrinfo(
            host.c_str(), absl::StrCat(port).c_str(), &hints, &addresses);
        error != 0) {
      return absl::UnavailableError(
          absl::StrCat("could not find ", host, ": ", ::gai_strerror(error)));
    }
    absl::Status status = absl::UnavailableError("no address");
    for (const addrinfo* a = addresses; a != nullptr; a = a->ai_next) {
      status = OpenAddress(*a);
      if (status.ok()) break;
      Close();
    }
    ::freeaddrinfo(addresses);
    return status;
  }

  absl::Status Send(std::string_view data) {
    while (!data.empty()) {
      const ssize_t sent = ::send(socket_, data.data(), data.size(), 0);
      if (sent > 0) {
        data.remove_prefix(static_cast<size_t>(sent));
      } else if (absl::Status status = WaitAfterError(POLLOUT); !status.ok()) {
        return status;
      }
    }
    return absl::OkStatus();
  }

  absl::StatusOr<std::string> Line() {
    size_t end;
    while ((end = received_.find("\r\n")) == std::string::npos) {
      if (received_.size() > 4096) {
        return absl::UnavailableError("not Memcache's protocol");
      }
      if (absl::Status status = Receive(); !status.ok()) return status;
    }
    std::string line = received_.substr(0, end);
    received_.erase(0, end + 2);
    return line;
  }

  absl::StatusOr<std::string> Bytes(size_t count) {
    while (received_.size() < count) {
      if (absl::Status status = Receive(); !status.ok()) return status;
    }
    std::string bytes = received_.substr(0, count);
    received_.erase(0, count);
    return bytes;
  }

 private:
  absl::Status OpenAddress(const addrinfo& address) {
    socket_ = ::socket(address.ai_family, address.ai_socktype,
                       address.ai_protocol);
    if (!open()) return Error();
    ::fcntl(socket_, F_SETFD, FD_CLOEXEC);
    ::fcntl(socket_, F_SETFL, ::fcntl(socket_, F_GETFL, 0) | O_NONBLOCK);
    if (::connect(socket_, address.ai_addr, address.ai_addrlen) == 0) {
      return absl::OkStatus();
    }
    if (errno != EINPROGRESS) return Error();
    if (absl::Status status = Wait(POLLOUT); !status.ok()) return status;
    socklen_t length = sizeof(errno);
    int error = 0;
    ::getsockopt(socket_, SOL_SOCKET, SO_ERROR, &error, &length);
    errno = error;
    return error == 0 ? absl::OkStatus() : Error();
  }

  absl::Status Receive() {
    char buffer[16384];
    while (true) {
      const ssize_t count = ::recv(socket_, buffer, sizeof(buffer), 0);
      if (count > 0) {
        received_.append(buffer, static_cast<size_t>(count));
        return absl::OkStatus();
      }
      if (count == 0) {
        return absl::UnavailableError("the server closed the connection");
      }
      if (absl::Status status = WaitAfterError(POLLIN); !status.ok()) {
        return status;
      }
    }
  }

  absl::Status WaitAfterError(short events) {
    if (errno == EINTR) return absl::OkStatus();
    if (errno != EAGAIN && errno != EWOULDBLOCK) return Error();
    return Wait(events);
  }

  absl::Status Wait(short events) {
    while (true) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline_ - Clock::now())
                            .count();
      if (left <= 0) return absl::DeadlineExceededError("timed out");
      pollfd waiting{socket_, events, 0};
      const int ready = ::poll(&waiting, 1,
                               static_cast<int>(std::min<int64_t>(left, 60000)));
      if (ready > 0) return absl::OkStatus();
      if (ready < 0 && errno != EINTR) return Error();
    }
  }

  static absl::Status Error() {
    return absl::UnavailableError(std::strerror(errno));
  }

  int socket_ = -1;
  std::string received_;
  Clock::time_point deadline_;
};

// Without its text, which can repeat what it was sent.
absl::Status UnexpectedAnswer(std::string_view line) {
  for (const std::string_view kind : {"SERVER_ERROR", "CLIENT_ERROR", "ERROR"}) {
    if (absl::StartsWith(line, kind)) {
      return absl::UnavailableError(
          absl::StrCat("Memcache answered with ", kind));
    }
  }
  return absl::UnavailableError("an unexpected answer from Memcache");
}

// One item: a second for the SHA could not be written together with it.
class MemcacheBackend : public SharedBackend {
 public:
  MemcacheBackend(MemcacheStoreOptions options, std::string key)
      : options_(std::move(options)), key_(std::move(key)) {}

  absl::StatusOr<Stored> Read(
      const std::optional<std::string>& last_sha) override {
    used_old_connection_ = connection_.open();
    absl::StatusOr<Stored> stored = Closing(Gets());
    if (stored.ok() && stored->features && stored->sha == last_sha) {
      stored->unchanged = true;
      stored->features.reset();
    }
    return stored;
  }

  absl::StatusOr<Stored> BeginWrite() override {
    used_old_connection_ = connection_.open();
    return Closing(Gets());
  }

  absl::StatusOr<Written> Write(const std::string& features,
                                const std::string& /*sha*/) override {
    return Closing(Put(features));
  }

  bool used_old_connection() const override { return used_old_connection_; }

 private:
  template <typename T>
  absl::StatusOr<T> Closing(absl::StatusOr<T> result) {
    if (!result.ok()) connection_.Close();
    return result;
  }

  absl::StatusOr<Stored> Gets() {
    connection_.SetDeadline(Clock::now() + options_.timeout);
    if (!connection_.open()) {
      if (absl::Status status = connection_.Open(options_.host, options_.port);
          !status.ok()) {
        return status;
      }
    }
    token_.clear();
    if (absl::Status status =
            connection_.Send(absl::StrCat("gets ", key_, "\r\n"));
        !status.ok()) {
      return status;
    }
    absl::StatusOr<std::string> line = connection_.Line();
    if (!line.ok()) return line.status();
    Stored stored;
    if (*line == "END") return stored;
    // VALUE <key> <flags> <bytes> <token>
    const std::vector<std::string> fields = absl::StrSplit(*line, ' ');
    size_t size = 0;
    if (fields.size() != 5 || fields[0] != "VALUE" ||
        !absl::SimpleAtoi(fields[3], &size) || size > kLargestItem) {
      return UnexpectedAnswer(*line);
    }
    const absl::StatusOr<std::string> value = connection_.Bytes(size + 2);
    if (!value.ok()) return value.status();
    line = connection_.Line();
    if (!line.ok()) return line.status();
    if (*line != "END") return UnexpectedAnswer(*line);
    // Kept even if the features cannot be read, so that they can be replaced.
    token_ = fields[4];
    stored.features =
        internal::ParseStored(std::string_view(*value).substr(0, size));
    if (stored.features) stored.sha = internal::FeaturesSha(*stored.features);
    return stored;
  }

  // Never an unconditional set, which would undo another process's write.
  absl::StatusOr<Written> Put(const std::string& features) {
    connection_.SetDeadline(Clock::now() + options_.timeout);
    if (absl::Status status = connection_.Send(absl::StrCat(
            token_.empty() ? "add " : "cas ", key_, " 0 0 ", features.size(),
            token_.empty() ? "" : " ", token_, "\r\n", features, "\r\n"));
        !status.ok()) {
      return status;
    }
    const absl::StatusOr<std::string> line = connection_.Line();
    if (!line.ok()) return line.status();
    if (*line == "STORED") return Written::kYes;
    if (*line == "NOT_STORED" || *line == "EXISTS" || *line == "NOT_FOUND") {
      return Written::kConflict;
    }
    if (absl::StrContains(*line, "too large")) {
      connection_.Close();  // some versions do not read the rest of it
      return Written::kTooLarge;
    }
    return UnexpectedAnswer(*line);
  }

  const MemcacheStoreOptions options_;
  const std::string key_;
  Connection connection_;
  std::string token_;  // of the item last read; "" if there was none
  bool used_old_connection_ = false;
};

}  // namespace

absl::StatusOr<std::shared_ptr<MemcacheFeatureStore>>
MemcacheFeatureStore::Create(MemcacheStoreOptions options) {
  internal::SharedStoreOptions shared{
      "Memcache", options.prefix, options.backoff, options.retry_update_count,
      options.refresh_interval};
  if (absl::Status status = internal::CheckSharedStoreOptions(shared);
      !status.ok()) {
    return status;
  }
  if (options.timeout.count() <= 0) {
    return absl::InvalidArgumentError("timeout must be more than 0");
  }
  return std::shared_ptr<MemcacheFeatureStore>(
      new MemcacheFeatureStore(std::make_unique<internal::SharedStore>(
          std::move(shared),
          [options = std::move(options)](const std::string& base)
              -> absl::StatusOr<std::unique_ptr<SharedBackend>> {
            const std::string key = absl::StrCat(base, "_features");
            if (key.size() > 250 ||
                !std::all_of(key.begin(), key.end(), [](unsigned char c) {
                  return absl::ascii_isgraph(c);
                })) {
              // Another client would shorten it in some other way.
              return absl::InvalidArgumentError(absl::StrCat(
                  "not a valid Memcache key: \"", key,
                  "\". Use a shorter prefix, without spaces"));
            }
            return std::make_unique<MemcacheBackend>(options, key);
          })));
}

MemcacheFeatureStore::MemcacheFeatureStore(
    std::unique_ptr<internal::SharedStore> store)
    : store_(std::move(store)) {}
MemcacheFeatureStore::~MemcacheFeatureStore() = default;

absl::Status MemcacheFeatureStore::Attach(const FeatureStoreTarget& target) {
  return store_->Attach(target);
}
void MemcacheFeatureStore::Close() { store_->Close(); }
bool MemcacheFeatureStore::connected() const { return store_->connected(); }

}  // namespace featurehub
