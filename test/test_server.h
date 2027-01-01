#ifndef FEATUREHUB_TEST_TEST_SERVER_H_
#define FEATUREHUB_TEST_TEST_SERVER_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

namespace featurehub::testing {

using std::chrono::milliseconds;

struct Request {
  std::string method;
  std::string target;                          // the path and query
  std::map<std::string, std::string> headers;  // by lowercase name
  std::string body;
  std::chrono::steady_clock::time_point at;
  int connection = 0;  // its number, from 1

  bool Has(const std::string& name) const { return headers.count(name) > 0; }
  std::string Header(const std::string& name) const {
    const auto it = headers.find(name);
    return it == headers.end() ? "" : it->second;
  }
};

// A FeatureHub Edge for tests, which writes exactly the bytes it is told to.
class TestServer {
 public:
  class Reply {
   public:
    Reply(TestServer* server, int socket) : server_(server), socket_(socket) {}
    void Raw(const std::string& bytes);
    void Send(int status, const std::string& body = "",
              const std::string& extra_headers = "");
    // Starts an event stream.
    void Stream(const std::string& content_type = "text/event-stream");
    void Event(const std::string& name, const std::string& data,
               const std::string& id = "");
    // Waits, or returns early if the server is stopping.
    void Wait(milliseconds time);
    void Hang() { Wait(std::chrono::minutes(1)); }
    // Sends nothing more until the client closes the connection. Returns false
    // if the server stops first.
    bool WaitForDrop();

   private:
    TestServer* server_;
    int socket_;
  };
  // Called with each request and its number, from 1. The connection closes
  // when it returns.
  using Handler = std::function<void(const Request&, int number, Reply&)>;

  explicit TestServer(Handler handler);
  ~TestServer();

  std::string url() const;
  // In the order the client connected.
  std::vector<Request> requests() const;
  int request_count() const { return static_cast<int>(requests().size()); }

 private:
  void Accept();
  void Serve(int socket, int connection);

  Handler handler_;
  int listener_ = -1;
  int port_ = 0;
  std::atomic<bool> stopping_{false};
  mutable std::mutex mutex_;
  std::condition_variable stopped_;
  std::vector<Request> requests_;
  std::vector<std::thread> threads_;
  std::thread accept_thread_;
};

// Polls a condition until it is true, or 10 seconds have passed.
bool Eventually(const std::function<bool()>& condition);

inline nlohmann::json Feature(const std::string& id, const std::string& key,
                              int version, const std::string& type,
                              nlohmann::json value) {
  return {{"id", id},       {"key", key},     {"l", false},
          {"type", type},   {"version", version}, {"value", std::move(value)}};
}

// A poll's body: one environment.
inline std::string Body(const nlohmann::json& features) {
  return nlohmann::json::array({{{"id", "isaan"}, {"features", features}}})
      .dump();
}

// featurehub-protocol.yaml request-urls.escapes: an Edge URL's query that HTTP
// libraries rewrite, and that must be sent as it is.
constexpr char kEscapes[] = "t=%7e%7E%41%2d%e0+x%20&flag&t=2";

}  // namespace featurehub::testing

#endif  // FEATUREHUB_TEST_TEST_SERVER_H_
