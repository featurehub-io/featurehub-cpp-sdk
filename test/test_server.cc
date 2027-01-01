#include "test/test_server.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <stdexcept>

#include "absl/strings/ascii.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "src/limits.h"

extern char** environ;

namespace featurehub::testing {
namespace {

// Tests change the environment and the SDK's limits: each starts afresh.
class Reset : public ::testing::EmptyTestEventListener {
  void OnTestStart(const ::testing::TestInfo&) override {
    std::vector<std::string> names = {"TZ"};
    for (char** entry = environ; *entry != nullptr; ++entry) {
      const std::string name = std::string(*entry).substr(
          0, std::string(*entry).find('='));
      if (name.rfind("FEATUREHUB_", 0) == 0) names.push_back(name);
    }
    for (const std::string& name : names) ::unsetenv(name.c_str());
    ::tzset();
    internal::Limits& limits = internal::Limits::Get();
    limits.min_poll_interval_ms = 5000;
    limits.short_connection_ms = 10000;
  }
};
[[maybe_unused]] const bool kResetAdded = [] {
  ::testing::UnitTest::GetInstance()->listeners().Append(new Reset);
  return true;
}();

}  // namespace

void TestServer::Reply::Raw(const std::string& bytes) {
  size_t sent = 0;
  while (sent < bytes.size()) {
    const ssize_t n = ::send(socket_, bytes.data() + sent, bytes.size() - sent, 0);
    if (n <= 0) return;
    sent += static_cast<size_t>(n);
  }
}

void TestServer::Reply::Send(int status, const std::string& body,
                             const std::string& extra_headers) {
  Raw(absl::StrCat("HTTP/1.1 ", status, " Status\r\nContent-Length: ",
                   body.size(), "\r\nConnection: close\r\n", extra_headers,
                   "\r\n", body));
}

void TestServer::Reply::Stream(const std::string& content_type) {
  Raw(absl::StrCat("HTTP/1.1 200 OK\r\nConnection: close\r\n",
                   content_type.empty()
                       ? ""
                       : absl::StrCat("Content-Type: ", content_type, "\r\n"),
                   "\r\n"));
}

void TestServer::Reply::Event(const std::string& name, const std::string& data,
                              const std::string& id) {
  Raw(absl::StrCat("event: ", name, "\n",
                   data.empty() ? "" : absl::StrCat("data: ", data, "\n"),
                   id.empty() ? "" : absl::StrCat("id: ", id, "\n"), "\n"));
}

void TestServer::Reply::Wait(milliseconds time) {
  std::unique_lock<std::mutex> lock(server_->mutex_);
  server_->stopped_.wait_for(lock, time,
                             [this] { return server_->stopping_.load(); });
}

bool TestServer::Reply::WaitForDrop() {
  while (!server_->stopping_) {
    pollfd waiting{socket_, POLLIN, 0};
    if (::poll(&waiting, 1, 20) <= 0) continue;
    char buffer[256];
    if (::recv(socket_, buffer, sizeof(buffer), 0) <= 0) return true;
  }
  return false;
}

TestServer::TestServer(Handler handler) : handler_(std::move(handler)) {
  std::signal(SIGPIPE, SIG_IGN);
  listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(listener_, reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) != 0 ||
      ::listen(listener_, 64) != 0) {
    throw std::runtime_error("the test server could not listen");
  }
  socklen_t length = sizeof(address);
  ::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length);
  port_ = ntohs(address.sin_port);
  accept_thread_ = std::thread([this] { Accept(); });
}

TestServer::~TestServer() {
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  stopped_.notify_all();
  accept_thread_.join();
  for (std::thread& thread : threads_) thread.join();
  ::close(listener_);
}

std::string TestServer::url() const {
  return absl::StrCat("http://127.0.0.1:", port_);
}

std::vector<Request> TestServer::requests() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return requests_;
}

void TestServer::Accept() {
  int connections = 0;
  while (!stopping_) {
    pollfd waiting{listener_, POLLIN, 0};
    if (::poll(&waiting, 1, 20) <= 0) continue;
    const int socket = ::accept(listener_, nullptr, nullptr);
    if (socket < 0) continue;
    threads_.emplace_back([this, socket, connection = ++connections] {
      Serve(socket, connection);
      ::close(socket);
    });
  }
}

void TestServer::Serve(int socket, int connection) {
  std::string in;
  size_t head = std::string::npos;
  size_t length = 0;
  Request request;
  while (true) {
    if (head == std::string::npos) {
      head = in.find("\r\n\r\n");
      if (head != std::string::npos) {
        std::vector<std::string> lines =
            absl::StrSplit(in.substr(0, head), "\r\n");
        const std::vector<std::string> first = absl::StrSplit(lines[0], ' ');
        request.method = first[0];
        request.target = first.at(1);
        for (size_t i = 1; i < lines.size(); ++i) {
          const std::pair<std::string, std::string> header =
              absl::StrSplit(lines[i], absl::MaxSplits(':', 1));
          request.headers[absl::AsciiStrToLower(header.first)] =
              std::string(absl::StripAsciiWhitespace(header.second));
        }
        (void)absl::SimpleAtoi(request.Header("content-length"), &length);
      }
    }
    if (head != std::string::npos && in.size() >= head + 4 + length) break;
    pollfd waiting{socket, POLLIN, 0};
    if (::poll(&waiting, 1, 20) <= 0) {
      if (stopping_) return;
      continue;
    }
    char buffer[4096];
    const ssize_t n = ::recv(socket, buffer, sizeof(buffer), 0);
    if (n <= 0) return;
    in.append(buffer, static_cast<size_t>(n));
  }
  request.body = in.substr(head + 4, length);
  request.at = std::chrono::steady_clock::now();
  int number = 0;
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    // A client may have given up an earlier one that is only read now.
    request.connection = connection;
    requests_.insert(
        std::upper_bound(requests_.begin(), requests_.end(), request,
                         [](const Request& a, const Request& b) {
                           return a.connection < b.connection;
                         }),
        request);
    number = static_cast<int>(requests_.size());
  }
  Reply reply(this, socket);
  handler_(request, number, reply);
}

bool Eventually(const std::function<bool()>& condition) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    if (condition()) return true;
    std::this_thread::sleep_for(milliseconds(5));
  }
  return condition();
}

}  // namespace featurehub::testing
