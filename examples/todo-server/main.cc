// A todo server whose titles depend on features, evaluated for each user.
//
//   FEATUREHUB_EDGE_URL=... FEATUREHUB_CLIENT_API_KEY=... todo_server
//
// It streams, or polls if FEATUREHUB_CONNECT_INTERVAL is set.
#include <httplib.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "featurehub/provider.h"
#include "openfeature/openfeature_api.h"

namespace {

using nlohmann::json;
using openfeature::EvaluationContext;

struct Todo {
  std::string id;
  std::string title;
  bool resolved = false;
};

// The shortest decimal that reads back as the number: 1, not 1.0.
std::string FormatNumber(double number) {
  char text[400];
  const auto end = std::to_chars(text, text + sizeof(text), number,
                                 std::chars_format::fixed);
  return std::string(text, end.ptr);
}

// A feature with no value set resolves to the default, with this reason.
template <typename T>
bool HasValue(const openfeature::FlagEvaluationDetails<T>& details) {
  return !details.GetErrorCode() &&
         details.GetReason() != openfeature::Reason::kDisabled;
}

class TodoServer {
 public:
  TodoServer(std::shared_ptr<openfeature::Client> features,
             std::shared_ptr<featurehub::FeatureHubProvider> provider)
      : features_(std::move(features)), provider_(std::move(provider)) {
    server_.Get("/health/readiness",
                [this](const httplib::Request&, httplib::Response& response) {
                  response.status = provider_->IsReady() ? 200 : 503;
                });
    server_.Get("/todo/:user", [this](const auto& request, auto& response) {
      SendTodos(request, response, 200);
    });
    server_.Post("/todo/:user", [this](const auto& request, auto& response) {
      Add(request, response);
    });
    server_.Delete("/todo/:user", [this](const auto& request, auto& response) {
      const std::lock_guard<std::mutex> lock(mutex_);
      todos_.erase(request.path_params.at("user"));
      response.status = 204;
    });
    server_.Put("/todo/:user/:id/resolve",
                [this](const auto& request, auto& response) {
                  Change(request, response, [](auto& todos, auto todo) {
                    todo->resolved = true;
                    (void)todos;
                  });
                });
    server_.Delete("/todo/:user/:id",
                   [this](const auto& request, auto& response) {
                     Change(request, response, [](auto& todos, auto todo) {
                       todos.erase(todo);
                     });
                   });
  }

  bool Listen(int port) { return server_.listen("0.0.0.0", port); }
  void Stop() { server_.stop(); }

 private:
  std::string ProcessTitle(std::string title, const EvaluationContext& user) {
    if (title == "buy") {
      const auto text = features_->GetStringDetails("FEATURE_STRING", "", user);
      if (HasValue(text)) title += " " + text.GetValue();
    } else if (title == "pay") {
      const auto number = features_->GetDoubleDetails("FEATURE_NUMBER", 0, user);
      if (HasValue(number)) title += " " + FormatNumber(number.GetValue());
    } else if (title == "find") {
      const auto object = features_->GetObjectDetails(
          "FEATURE_JSON", openfeature::Value(), user);
      if (HasValue(object)) {
        const auto* const fields = object.GetValue().AsStructure();
        if (fields != nullptr && fields->count("foo") > 0) {
          title += " " + fields->at("foo").AsString().value_or("");
        }
      }
    }
    if (features_->GetBooleanValue("FEATURE_TITLE_TO_UPPERCASE", false, user)) {
      std::transform(title.begin(), title.end(), title.begin(),
                     [](unsigned char c) { return std::toupper(c); });
    }
    return title;
  }

  void SendTodos(const httplib::Request& request, httplib::Response& response,
                 int status) {
    const std::string user = request.path_params.at("user");
    std::vector<Todo> todos;
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      if (const auto it = todos_.find(user); it != todos_.end()) {
        todos = it->second;
      }
    }
    const EvaluationContext context =
        EvaluationContext::Builder().WithTargetingKey(user).Build();
    json body = json::array();
    for (const Todo& todo : todos) {
      body.push_back({{"id", todo.id},
                      {"title", ProcessTitle(todo.title, context)},
                      {"resolved", todo.resolved}});
    }
    response.status = status;
    response.set_content(body.dump(), "application/json");
  }

  void Add(const httplib::Request& request, httplib::Response& response) {
    const json body = json::parse(request.body, nullptr, false);
    Todo todo;
    try {
      todo = {body.at("id").get<std::string>(),
              body.at("title").get<std::string>(),
              body.value("resolved", false)};
    } catch (const json::exception&) {
      response.status = 400;
      return;
    }
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      todos_[request.path_params.at("user")].push_back(std::move(todo));
    }
    SendTodos(request, response, 201);
  }

  template <typename Apply>
  void Change(const httplib::Request& request, httplib::Response& response,
              Apply apply) {
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      std::vector<Todo>& todos = todos_[request.path_params.at("user")];
      const auto todo =
          std::find_if(todos.begin(), todos.end(), [&request](const Todo& t) {
            return t.id == request.path_params.at("id");
          });
      if (todo == todos.end()) {
        response.status = 404;
        return;
      }
      apply(todos, todo);
    }
    SendTodos(request, response, 200);
  }

  std::shared_ptr<openfeature::Client> features_;
  std::shared_ptr<featurehub::FeatureHubProvider> provider_;
  httplib::Server server_;
  std::mutex mutex_;
  std::map<std::string, std::vector<Todo>> todos_;
};

}  // namespace

int main() {
  // Before any thread starts, so that they all leave these to sigwait below.
  sigset_t stop_signals;
  sigemptyset(&stop_signals);
  sigaddset(&stop_signals, SIGINT);
  sigaddset(&stop_signals, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &stop_signals, nullptr);

  const auto provider = featurehub::FeatureHubProvider::Create();
  if (!provider.ok()) {
    std::cerr << provider.status() << "\n";
    return 1;
  }
  auto& api = openfeature::OpenFeatureAPI::GetInstance();
  api.SetProviderAndWait(*provider);

  TodoServer server(api.GetClient(), *provider);
  std::thread([&server, &stop_signals] {
    int signal = 0;
    sigwait(&stop_signals, &signal);
    server.Stop();
  }).detach();

  const char* const port = std::getenv("PORT");
  const int port_number = port == nullptr ? 8099 : std::atoi(port);
  std::cout << "Listening on port " << port_number << std::endl;
  const bool listened = server.Listen(port_number);
  api.Shutdown();
  if (!listened) std::cerr << "Could not listen\n";
  return listened ? 0 : 1;
}
