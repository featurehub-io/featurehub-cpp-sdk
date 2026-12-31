#include "featurehub/provider.h"

#include <atomic>
#include <cmath>
#include <mutex>
#include <type_traits>
#include <utility>

#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "src/config.h"
#include "src/context.h"
#include "src/dispatcher.h"
#include "src/js.h"
#include "src/polling_transport.h"
#include "src/repository_impl.h"
#include "src/streaming_transport.h"

namespace featurehub {
namespace {

using Clock = std::chrono::steady_clock;
using internal::Attributes;
using nlohmann::json;
using openfeature::ErrorCode;
using openfeature::FlagMetadata;
using openfeature::Reason;
using openfeature::ResolutionDetails;
using openfeature::Value;

constexpr char kAnotherUser[] =
    "a server-evaluated API key is for one user, and this context is another's "
    "(having no targeting key counts as another): shut this provider down and "
    "create a new one";

// The value converted to the kind asked for, or why it cannot be.
template <typename T>
struct Converted {
  std::optional<T> value;
  ErrorCode error = ErrorCode::kTypeMismatch;
};

Value ToOpenFeatureValue(const json& value) {
  switch (value.type()) {
    case json::value_t::object: {
      std::map<std::string, Value> structure;
      for (const auto& [name, member] : value.items()) {
        structure.emplace(name, ToOpenFeatureValue(member));
      }
      return Value(structure);
    }
    case json::value_t::array: {
      std::vector<Value> list;
      for (const json& element : value) {
        list.push_back(ToOpenFeatureValue(element));
      }
      return Value(list);
    }
    case json::value_t::string:
      return Value(value.get<std::string>());
    case json::value_t::boolean:
      return Value(value.get<bool>());
    case json::value_t::number_integer:
      return Value(value.get<int64_t>());
    case json::value_t::number_unsigned:
      if (value.get<uint64_t>() <= static_cast<uint64_t>(INT64_MAX)) {
        return Value(value.get<int64_t>());
      }
      return Value(value.get<double>());
    case json::value_t::number_float:
      return Value(value.get<double>());
    default:
      return Value();
  }
}

// Interceptors can give a string for a feature of any type.
Converted<bool> Convert(const json& value, bool /*kind*/) {
  if (value.is_boolean()) return {value.get<bool>()};
  if (value == "true") return {true};
  if (value == "false") return {false};
  return {};
}

Converted<std::string> Convert(const json& value, const std::string& /*kind*/) {
  if (value.is_structured()) return {};
  return {internal::JsToString(value)};
}

Converted<double> Convert(const json& value, double /*kind*/) {
  if (value.is_number()) return {value.get<double>()};
  double number = 0;
  if (value.is_string() &&
      absl::SimpleAtod(value.get_ref<const std::string&>(), &number) &&
      std::isfinite(number)) {
    return {number};
  }
  return {};
}

Converted<int64_t> Convert(const json& value, int64_t /*kind*/) {
  // As integers where possible: a double does not hold all of them exactly.
  if (value.is_number_unsigned()) {
    if (value.get<uint64_t>() > static_cast<uint64_t>(INT64_MAX)) return {};
    return {value.get<int64_t>()};
  }
  if (value.is_number_integer()) return {value.get<int64_t>()};
  int64_t integer = 0;
  if (value.is_string() &&
      absl::SimpleAtoi(value.get_ref<const std::string&>(), &integer)) {
    return {integer};
  }
  const Converted<double> number = Convert(value, double{});
  if (!number.value || std::trunc(*number.value) != *number.value ||
      *number.value < -9223372036854775808.0 ||
      *number.value >= 9223372036854775808.0) {
    return {};
  }
  return {static_cast<int64_t>(*number.value)};
}

Converted<Value> Convert(const json& value, const Value& /*kind*/) {
  if (value.is_string()) {
    const auto parsed = internal::ParseJson(value.get_ref<const std::string&>());
    if (!parsed) return {std::nullopt, ErrorCode::kParseError};
    if (!parsed->is_object()) return {};
    return {ToOpenFeatureValue(*parsed)};
  }
  if (!value.is_object()) return {};
  return {ToOpenFeatureValue(value)};
}

template <typename T>
constexpr FeatureType TypeOf() {
  if constexpr (std::is_same_v<T, bool>) return FeatureType::kBoolean;
  if constexpr (std::is_same_v<T, std::string>) return FeatureType::kString;
  if constexpr (std::is_same_v<T, Value>) return FeatureType::kJson;
  return FeatureType::kNumber;
}

template <typename T>
std::unique_ptr<ResolutionDetails<T>> ErrorDetails(
    T default_value, ErrorCode code, std::string message,
    const FlagMetadata& metadata = {}) {
  return std::make_unique<ResolutionDetails<T>>(
      std::move(default_value), Reason::kError, std::nullopt, metadata, code,
      std::move(message));
}

FlagMetadata MetadataOf(const FeatureState& feature) {
  FlagMetadata metadata;
  for (const auto& [name, value] : feature.properties) {
    metadata.data[name] = value;
  }
  if (feature.version >= 0) metadata.data["featureVersion"] = feature.version;
  metadata.data["featureType"] = std::string(ToString(feature.type));
  return metadata;
}

// OpenFeature's rules, in order: see openfeature-resolution.yaml.
template <typename T>
std::unique_ptr<ResolutionDetails<T>> ResolveFromEvaluation(
    std::string_view flag, T default_value, const Evaluation& evaluation) {
  if (evaluation.feature == nullptr) {
    return ErrorDetails(std::move(default_value), ErrorCode::kFlagNotFound,
                        absl::StrCat("there is no feature \"", flag, "\""));
  }
  const FeatureState& feature = *evaluation.feature;
  const FlagMetadata metadata = MetadataOf(feature);
  if (feature.type != TypeOf<T>()) {
    return ErrorDetails(std::move(default_value), ErrorCode::kTypeMismatch,
                        absl::StrCat("the feature \"", flag, "\" is a ",
                                     ToString(feature.type)),
                        metadata);
  }
  if (evaluation.value.is_null()) {
    return std::make_unique<ResolutionDetails<T>>(
        std::move(default_value), Reason::kDisabled, evaluation.strategy_id,
        metadata);
  }
  Converted<T> converted = Convert(evaluation.value, default_value);
  if (!converted.value) {
    return ErrorDetails(
        std::move(default_value), converted.error,
        absl::StrCat("the value of \"", flag, "\" ",
                     converted.error == ErrorCode::kParseError
                         ? "is not valid JSON"
                         : "is not of the type asked for"),
        metadata);
  }
  const Reason reason = !evaluation.strategy_id ? Reason::kStatic
                        : evaluation.split      ? Reason::kSplit
                                                : Reason::kTargetingMatch;
  return std::make_unique<ResolutionDetails<T>>(
      *std::move(converted.value), reason, evaluation.strategy_id, metadata);
}

}  // namespace

// Everything but the interface, so that callbacks can hold on to it weakly.
class FeatureHubProvider::Core : public std::enable_shared_from_this<Core> {
 public:
  explicit Core(internal::Config config) : config_(std::move(config)) {}

  absl::Status Init(const openfeature::EvaluationContext& ctx);
  void Shutdown();

  template <typename T>
  std::unique_ptr<ResolutionDetails<T>> Resolve(
      std::string_view flag, T default_value,
      const openfeature::EvaluationContext& ctx);

  absl::Status SetContext(const openfeature::EvaluationContext& ctx);

  std::shared_ptr<FeatureRepository> repository() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return session_ == nullptr ? nullptr : session_->repository;
  }

  // Let go without the lock: a listener may hold the last reference to the
  // provider, and this with it.
  template <typename Listeners>
  void Remove(Listeners* listeners, int id) {
    typename Listeners::node_type removed;
    const std::lock_guard<std::mutex> lock(mutex_);
    removed = listeners->extract(id);
  }

  int AddEventListener(EventListener listener) {
    const std::lock_guard<std::mutex> lock(mutex_);
    event_listeners_[next_listener_] = std::move(listener);
    return next_listener_++;
  }
  void RemoveEventListener(int id) {
    Remove(&event_listeners_, id);
  }

  int AddConnectionEventListener(
      FeatureRepository::ConnectionEventListener listener);
  void RemoveConnectionEventListener(int id) {
    Remove(&connection_listeners_, id);
  }

 private:
  // From one Init to its Shutdown. A provider can be registered again.
  struct Session {
    uint64_t number = 0;  // 1 for a provider's first
    std::shared_ptr<FeatureRepository> repository;
    std::unique_ptr<Transport> transport;
    // The generation of the context it was started with.
    uint64_t first_generation = 0;
    // Those attached, or being attached: one that refused may be another
    // provider's.
    std::mutex stores_mutex;
    std::vector<std::shared_ptr<FeatureStore>> stores;
    // Held by a resolution with a source that is sent the context: there is
    // one context at a time.
    std::timed_mutex context_mutex;
    // With that lock: how often SetContext, or a listener that a change was
    // being told to, has changed the context. A call that it happens to while
    // it tells listeners does not go back to its own.
    uint64_t replacements = 0;

    enum class Phase { kInitialising, kTimedOut, kReady, kFatal, kClosed };
    // Guarded by the Core's mutex.
    Phase phase = Phase::kInitialising;
    bool reported_stale = false;
    // See UserIn.
    std::optional<std::string> user;
  };

  std::shared_ptr<Session> session() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return session_;
  }

  // Makes the session, and starts it. Null if there already is one, and an
  // error if the provider is another user's.
  absl::StatusOr<std::shared_ptr<Session>> StartSession(
      const Attributes& context, Clock::time_point deadline);
  void Listen(const std::shared_ptr<Session>& session);
  // `arrived` is whether Init's wait ended with features.
  absl::Status FinishInit(const std::shared_ptr<Session>& session,
                          bool arrived);
  void OnReadiness(const std::shared_ptr<Session>& session, Readiness readiness);
  void OnConnectionEvent(const std::shared_ptr<Session>& session,
                         ConnectionEvent event);
  // Counts whoever waits for a session's features. When polling passively only
  // they ask for them again, at most once an interval.
  class Waiting {
   public:
    explicit Waiting(const Session& session) : repository_(session.repository) {
      ++repository_->impl().waiting;
    }
    ~Waiting() { --repository_->impl().waiting; }
    Waiting(const Waiting&) = delete;
    Waiting& operator=(const Waiting&) = delete;

   private:
    const std::shared_ptr<FeatureRepository> repository_;
  };
  void CloseSession(Session& session);
  // Called after LockStores. The stores may be the next session's by
  // now, which attached them after this one was shut down.
  void CloseOwnStores(Session& session) const {
    if (last_to_attach_ == session.number) CloseStores(session);
  }
  // Not for ever: a store of the application's own may be waiting for whoever
  // waits for this.
  std::unique_lock<std::timed_mutex> LockStores() {
    return std::unique_lock<std::timed_mutex>(attaching_mutex_,
                                              internal::kListenerPatience);
  }
  static void CloseStores(Session& session) {
    std::vector<std::shared_ptr<FeatureStore>> stores;
    {
      const std::lock_guard<std::mutex> lock(session.stores_mutex);
      stores = session.stores;
    }
    for (const auto& store : stores) store->Close();
  }
  // The user key of a context, "" if it has none.
  static std::string UserOf(const Attributes& context) {
    const auto wire = internal::WireAttributes(context);
    const auto it = wire.find("userkey");
    return it == wire.end() ? "" : absl::StrJoin(it->second, ",");
  }
  // The one user of a source that is sent the context: the user key, empty for
  // an anonymous one. Not known until a context says. A server-evaluated key's
  // is the provider's for good: closing it does not change whose it is. Called
  // with the lock held.
  std::optional<std::string>& UserIn(Session& session) {
    return config_.server_evaluated_key ? user_ : session.user;
  }
  // Whether a context is the session's user's. The first one says who that is.
  bool IsTheUser(Session& session, const Attributes& context) {
    std::string user = UserOf(context);
    const std::lock_guard<std::mutex> lock(mutex_);
    std::optional<std::string>& known = UserIn(session);
    if (known) return *known == user;
    known = std::move(user);
    return true;
  }
  // Whether a running session can be initialised with a context. One with no
  // user key says nothing about who the user is, and is accepted for another
  // domain, but not after an Init that failed, if the user is known by now.
  bool IsForInit(Session& session, const Attributes& context, bool failed) {
    const std::string user = UserOf(context);
    if (!user.empty()) return IsTheUser(session, context);
    const std::lock_guard<std::mutex> lock(mutex_);
    const std::optional<std::string>& known = UserIn(session);
    return !failed || !known || known->empty();
  }
  // Whether a context is refused though the provider is not running.
  bool IsAnothersWhileClosed(const Attributes& context) const {
    const std::string user = UserOf(context);
    const std::lock_guard<std::mutex> lock(mutex_);
    return user_ && *user_ != user;
  }
  bool IsInitialising(const Session& session) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return session.phase == Session::Phase::kInitialising;
  }
  bool IsClosed(const Session& session) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return session.phase == Session::Phase::kClosed;
  }

  // Called with the lock held; Drain is called once it is released. What still
  // waits when the session has been replaced is dropped: it would be taken for
  // the new one's.
  template <typename Listener, typename Event>
  void Post(const Session& session, Listener listener, Event event) {
    dispatcher_.Post([this, number = session.number,
                      listener = std::move(listener),
                      event = std::move(event)] {
      {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (number != sessions_) return;
      }
      listener(event);
    });
  }
  void PostEvent(const Session& session, const ProviderEvent& event) {
    for (const auto& [id, listener] : event_listeners_) {
      Post(session, listener, event);
    }
  }
  void PostReady(Session& session) {
    session.phase = Session::Phase::kReady;
    PostEvent(session, {ProviderEventType::kReady, {}, std::nullopt, ""});
    if (session.repository->impl().stopped()) PostStale(session);
  }
  void PostStale(Session& session) {
    if (session.reported_stale) return;
    session.reported_stale = true;
    const std::string failure = session.repository->failure_message();
    PostEvent(session,
              {ProviderEventType::kStale,
               {},
               std::nullopt,
               failure.empty() ? "the environment is stale" : failure});
  }
  void PostFatal(Session& session) {
    session.phase = Session::Phase::kFatal;
    PostEvent(session,
              {ProviderEventType::kError,
               {},
               ErrorCode::kProviderFatal,
               session.repository->failure_message()});
  }
  void Drain() {
    dispatcher_.DrainApplications(shared_from_this(), [this] {
      config_.options.log(LogLevel::kError,
                          "an event listener threw an exception");
    });
  }

  // Called with `lock` on the session's context_mutex, and `deferral` on its
  // repository. Makes `context` the source's, and waits for its features.
  // False if they are not held by the deadline, or cannot be. The lock is
  // released while listeners are told of the change.
  bool HoldContext(Session& session, const Attributes& context,
                   Clock::time_point deadline, bool ask_again,
                   std::unique_lock<std::timed_mutex>& lock,
                   FeatureRepository::Impl::Deferral& deferral) const;

  // The same for a context the application asks for: a request for it that
  // failed is made again.
  bool AskForContext(Session& session, const Attributes& context,
                     Clock::time_point deadline) const;

  // Calls the session's transport, if it has one yet. A custom one can throw:
  // that is logged, and the features held are used.
  template <typename Call>
  void AskTransport(const Session& session, Call call) const {
    Transport* transport = nullptr;
    {
      const std::lock_guard<std::mutex> lock(mutex_);
      transport = session.transport.get();
    }
    if (transport == nullptr) return;
    std::string error = "an unknown exception was thrown";
    try {
      call(*transport);
      return;
    } catch (const std::exception& e) {
      error = e.what();
    } catch (...) {  // logged below
    }
    config_.options.log(LogLevel::kError,
                        absl::StrCat("the transport failed: ", error));
  }
  void RefreshIfStale(const Session& session,
                      std::chrono::milliseconds max_wait) const {
    AskTransport(session, [max_wait](Transport& transport) {
      transport.RefreshIfStale(max_wait);
    });
  }

  const internal::Config config_;

  mutable std::mutex mutex_;
  std::shared_ptr<Session> session_;
  uint64_t sessions_ = 0;  // how many there have been
  std::optional<std::string> user_;  // see UserIn
  int next_listener_ = 1;
  internal::Listeners<EventListener> event_listeners_;
  internal::Listeners<FeatureRepository::ConnectionEventListener>
      connection_listeners_;
  internal::Dispatcher dispatcher_;
  // Held while a session attaches its stores, or closes them without having
  // been shut down: the next session attaches the same ones.
  std::timed_mutex attaching_mutex_;
  // The number of the session that did.
  std::atomic<uint64_t> last_to_attach_{0};
};

absl::StatusOr<std::shared_ptr<FeatureHubProvider::Core::Session>>
FeatureHubProvider::Core::StartSession(const Attributes& context,
                                       Clock::time_point deadline) {
  auto session = std::make_shared<Session>();
  session->repository = std::make_shared<FeatureRepository>();
  FeatureRepository& repository = *session->repository;
  repository.impl().SetLog(config_.options.log);
  if (!config_.client_evaluated) repository.impl().ChangeContext(context);
  session->first_generation = repository.CurrentContext().generation;
  Listen(session);  // before another thread can use it
  {
    std::string user = UserOf(context);
    const std::lock_guard<std::mutex> lock(mutex_);
    if (session_ != nullptr) return nullptr;
    if (!config_.client_evaluated) {
      std::optional<std::string>& known = UserIn(*session);
      if (known && *known != user) {
        return absl::InvalidArgumentError(kAnotherUser);
      }
      // With no user key it is nobody's yet: often only a global context is
      // known now, and the first resolution says who the user is.
      if (!user.empty()) known = std::move(user);
    }
    session->number = ++sessions_;
    session_ = session;
  }

  // Stored features are available before the connection starts.
  FeatureStoreTarget store_target;
  store_target.repository = session->repository;
  store_target.api_key = config_.options.api_key;
  store_target.environment_id =
      internal::EnvironmentId(config_.options.api_key);
  store_target.client_evaluated =
      absl::StrContains(config_.options.api_key, '*');
  store_target.read_only = config_.options.read_only;
  store_target.log = config_.options.log;
  // Listeners are told what the stores and the connection bring as they start
  // once the connection can be asked for more.
  const FeatureRepository::Impl::Deferral deferral(repository.impl());
  std::unique_lock<std::timed_mutex> attaching = LockStores();
  last_to_attach_ = session->number;
  for (const auto& store : config_.options.stores) {
    if (IsClosed(*session)) break;
    if (store == nullptr) continue;
    {
      const std::lock_guard<std::mutex> lock(session->stores_mutex);
      session->stores.push_back(store);
    }
    store_target.max_wait = std::max(
        std::chrono::milliseconds(0),
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                              Clock::now()));
    absl::Status status = absl::UnknownError("an exception was thrown");
    try {
      status = store->Attach(store_target);
    } catch (...) {  // logged below
    }
    if (!status.ok()) {
      {
        const std::lock_guard<std::mutex> lock(session->stores_mutex);
        session->stores.pop_back();
      }
      config_.options.log(LogLevel::kError,
                          absl::StrCat("carrying on without a feature store: ",
                                       status.message()));
    }
  }
  if (IsClosed(*session)) CloseOwnStores(*session);  // meanwhile
  if (attaching.owns_lock()) attaching.unlock();
  if (!config_.has_source || IsClosed(*session)) return session;

  TransportTarget target = config_.target;
  target.repository = session->repository;
  const uint64_t generation = repository.CurrentContext().generation;
  std::unique_ptr<Transport> transport;
  try {
    if (config_.options.transport_factory) {
      transport = config_.options.transport_factory(target);
    } else if (target.mode == ConnectMode::kStreaming) {
      transport =
          std::make_unique<internal::StreamingTransport>(std::move(target));
    } else {
      transport =
          std::make_unique<internal::PollingTransport>(std::move(target));
    }
    if (transport != nullptr) {
      transport->Start();
    } else {
      repository.NotifyFailure("transport_factory returned no transport");
    }
  } catch (const std::exception& e) {
    repository.NotifyFailure(
        absl::StrCat("the transport did not start: ", e.what()));
  } catch (...) {
    repository.NotifyFailure(
        "the transport did not start: an unknown exception was thrown");
  }
  bool closed = false;
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    closed = session->phase == Session::Phase::kClosed;
    if (!closed) session->transport = std::move(transport);
  }
  if (closed) {
    if (transport != nullptr) transport->Close();
  } else if (repository.CurrentContext().generation != generation) {
    // Whoever changed it may have found no transport to tell.
    AskTransport(*session,
                 [](Transport& started) { started.ContextChanged(); });
  }
  return session;
}

void FeatureHubProvider::Core::Listen(const std::shared_ptr<Session>& session) {
  // Weakly, as the session holds the repository.
  const std::weak_ptr<Core> weak_core = weak_from_this();
  const std::weak_ptr<Session> weak_session = session;
  const auto with = [weak_core, weak_session](auto call) {
    const auto core = weak_core.lock();
    const auto session = weak_session.lock();
    if (core != nullptr && session != nullptr) call(*core, session);
  };
  FeatureRepository::Impl::ProviderListeners listeners;
  listeners.readiness = [with](Readiness readiness) {
    with([readiness](Core& core, const std::shared_ptr<Session>& session) {
      core.OnReadiness(session, readiness);
    });
  };
  listeners.connection = [with](ConnectionEvent event) {
    with([event](Core& core, const std::shared_ptr<Session>& session) {
      core.OnConnectionEvent(session, event);
    });
  };
  listeners.features = [with](const std::vector<std::string>& keys) {
    with([&keys](Core& core, const std::shared_ptr<Session>& session) {
      const std::lock_guard<std::mutex> lock(core.mutex_);
      if (session->phase != Session::Phase::kReady) return;
      core.PostEvent(*session, {ProviderEventType::kConfigurationChanged, keys,
                                std::nullopt, ""});
    });
  };
  listeners.drain = [weak_core] {
    if (const auto core = weak_core.lock()) core->Drain();
  };
  session->repository->impl().SetProviderListeners(std::move(listeners));
}

absl::Status FeatureHubProvider::Core::Init(
    const openfeature::EvaluationContext& ctx) {
  // The time it takes to start is part of the wait.
  const Clock::time_point deadline =
      Clock::now() + config_.options.wait_for_ready;
  Attributes context;
  if (!config_.client_evaluated) {
    absl::StatusOr<Attributes> mapped = internal::MapEvaluationContext(ctx);
    if (!mapped.ok()) return mapped.status();
    context = *std::move(mapped);
  }
  // A provider registered for a second domain is already running. Whether an
  // earlier Init has failed is asked first: one that fails during this one is
  // not asked for again.
  std::shared_ptr<Session> current;
  bool ready = false;
  bool timed_out = false;
  bool failed = false;
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    current = session_;
    if (current != nullptr) {
      ready = current->phase == Session::Phase::kReady;
      timed_out = current->phase == Session::Phase::kTimedOut;
      failed = timed_out || current->phase == Session::Phase::kFatal;
    }
  }
  if (current == nullptr) {
    absl::StatusOr<std::shared_ptr<Session>> started =
        StartSession(context, deadline);
    if (!started.ok()) return started.status();
    current = *std::move(started);
  }
  if (current == nullptr) current = session();
  if (current == nullptr) return absl::CancelledError("shut down");
  if (!config_.client_evaluated) {
    if (!IsForInit(*current, context, failed)) {
      return absl::InvalidArgumentError(kAnotherUser);
    }
  }
  // The connection is still the last Init's, with the context of that time. A
  // transport_factory's is only told of a context if it is sent one.
  if (timed_out &&
      !(config_.client_evaluated && config_.options.transport_factory)) {
    return FinishInit(current, AskForContext(*current, context, deadline));
  }
  // It goes on as it was, and asks for nothing. But if its features are a
  // store's, and its only request has failed, nothing else would ask again.
  if (ready) {
    if (config_.client_evaluated && !config_.options.transport_factory &&
        config_.target.mode != ConnectMode::kStreaming &&
        config_.target.poll_interval.count() == 0) {
      AskForContext(*current, context, deadline);
    }
    return absl::OkStatus();
  }
  const Waiting waiting(*current);
  // One that failed before this began to wait is asked for again.
  if (config_.target.mode == ConnectMode::kPassivePolling) {
    RefreshIfStale(*current, std::chrono::milliseconds(0));
  }
  const bool arrived = current->repository->impl().WaitForFeatures(deadline);
  return FinishInit(current, arrived);
}

absl::Status FeatureHubProvider::Core::FinishInit(
    const std::shared_ptr<Session>& session, bool arrived) {
  absl::Status status = absl::OkStatus();
  bool fatal = false;
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    using Phase = Session::Phase;
    const FeatureRepository& repository = *session->repository;
    const Readiness readiness = repository.readiness();
    // Readiness is Stale if the context has changed since they arrived, and
    // Failed if they are a store's and FeatureHub has rejected the provider.
    const bool usable =
        (arrived && readiness != Readiness::kFailed) ||
        readiness == Readiness::kReady ||
        (readiness == Readiness::kStale && session->repository->impl().stopped());
    if (session->phase == Phase::kClosed) {
      status = absl::CancelledError("the provider was shut down");
    } else if (usable) {
      if (session->phase != Phase::kReady) PostReady(*session);
    } else if (readiness == Readiness::kFailed) {
      status = absl::PermissionDeniedError(
          absl::StrCat("PROVIDER_FATAL: ", repository.failure_message()));
      fatal = session->phase != Phase::kFatal;
      if (fatal) PostFatal(*session);
    } else {
      const bool gave_up = session->repository->impl().gave_up();
      const std::string message =
          gave_up ? "the request for features failed, and a poll interval of 0 "
                    "makes no other"
                  : absl::StrCat("FeatureHub did not become ready within ",
                                 config_.options.wait_for_ready.count(), "ms");
      status = gave_up ? absl::UnavailableError(message)
                       : absl::DeadlineExceededError(message);
      if (session->phase == Phase::kInitialising) {
        session->phase = Phase::kTimedOut;
        PostEvent(*session, {ProviderEventType::kError,
                             {},
                             ErrorCode::kGeneral,
                             message});
      }
    }
  }
  // After a timeout they stay: the features may still come from either side.
  if (fatal) {
    const auto lock = LockStores();
    CloseOwnStores(*session);
  }
  Drain();
  return status;
}

void FeatureHubProvider::Core::OnReadiness(
    const std::shared_ptr<Session>& session, Readiness readiness) {
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    // Init reports how it went itself; this is for what comes after it gave up.
    if (session->phase != Session::Phase::kTimedOut) return;
    if (readiness == Readiness::kFailed) {
      PostFatal(*session);
    } else if (readiness != Readiness::kNotReady) {
      // Stale if it changed again at once: it holds features all the same.
      PostReady(*session);
    }
  }
  if (readiness == Readiness::kFailed) {
    const auto lock = LockStores();
    CloseOwnStores(*session);
  }
}

void FeatureHubProvider::Core::OnConnectionEvent(
    const std::shared_ptr<Session>& session, ConnectionEvent event) {
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (session->phase == Session::Phase::kClosed) return;
    for (const auto& [id, listener] : connection_listeners_) {
      Post(*session, listener, event);
    }
    // Before the provider is ready, PostReady does this.
    if (session->phase == Session::Phase::kReady) PostStale(*session);
  }
}

int FeatureHubProvider::Core::AddConnectionEventListener(
    FeatureRepository::ConnectionEventListener listener) {
  int id = 0;
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    id = next_listener_++;
    if (session_ != nullptr) {
      const FeatureRepository& repository = *session_->repository;
      if (repository.connection_failed()) {
        Post(*session_, listener, ConnectionEvent::kConnectionFailed);
      }
      if (repository.environment_stale()) {
        Post(*session_, listener, ConnectionEvent::kEnvironmentStale);
      }
    }
    connection_listeners_[id] = std::move(listener);
  }
  Drain();
  return id;
}

void FeatureHubProvider::Core::Shutdown() {
  std::shared_ptr<Session> closing;
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    closing = std::move(session_);
    session_ = nullptr;
    if (closing == nullptr) return;
    closing->phase = Session::Phase::kClosed;
  }
  CloseSession(*closing);
}

void FeatureHubProvider::Core::CloseSession(Session& session) {
  session.repository->impl().Close();
  if (session.transport != nullptr) session.transport->Close();
  CloseStores(session);
  const Clock::time_point deadline = Clock::now() + internal::kListenerPatience;
  dispatcher_.WaitForOwnThread(deadline);
  session.repository->impl().WaitForListeners(deadline);
}

bool FeatureHubProvider::Core::HoldContext(Session& session,
                                           const Attributes& context,
                                           Clock::time_point deadline,
                                           bool ask_again,
                                           std::unique_lock<std::timed_mutex>& lock,
                                           FeatureRepository::Impl::Deferral&
                                               deferral) const {
  FeatureRepository::Impl& repository = session.repository->impl();
  const auto context_changed = [](Transport& transport) {
    transport.ContextChanged();
  };
  const Waiting waiting(session);
  // Whose listeners this thread is telling.
  static thread_local const Session* telling = nullptr;
  const bool is_set = ask_again;  // not by a resolution
  bool replaced = false;
  for (bool asked = false;; ask_again = false) {
    const bool changed = !replaced && repository.ChangeContext(context);
    if (changed && (is_set || telling == &session)) ++session.replacements;
    if (repository.HoldsCurrentContext()) {
      // They may be a store's, and the source's request have failed.
      if (ask_again && !repository.stopped() &&
          !repository.HasSourceAnswered()) {
        AskTransport(session, context_changed);
      }
      return true;
    }
    if (repository.stopped()) return false;
    if (changed || ask_again) {
      AskTransport(session, context_changed);
      asked = true;
    } else if (!asked) {
      // When polling passively, resolutions are what retries a failure.
      RefreshIfStale(session, std::chrono::milliseconds(0));
      // Init has waited for the first context's: only a change is waited for.
      if (session.repository->readiness() == Readiness::kNotReady &&
          session.repository->CurrentContext().generation ==
              session.first_generation) {
        return false;
      }
    }
    if (!deferral.HasWaiting()) return repository.WaitForFeatures(deadline);
    // Listeners are told now, rather than once the features are here. One may
    // change the context again: that is the one to wait for then, though a
    // resolution never uses another context's features. A resolution on another
    // thread may do so too, but this one then changes it back.
    const uint64_t replacements = session.replacements;
    const Session* const was_telling = std::exchange(telling, &session);
    lock.unlock();
    deferral.Tell();
    telling = was_telling;
    if (!lock.try_lock_until(deadline)) return false;
    replaced = replaced || session.replacements != replacements;
    if (replaced && !is_set) return false;
  }
}

bool FeatureHubProvider::Core::AskForContext(Session& session,
                                             const Attributes& context,
                                             Clock::time_point deadline) const {
  FeatureRepository::Impl& repository = session.repository->impl();
  const uint64_t failed_polls = repository.failed_polls;
  FeatureRepository::Impl::Deferral deferral(repository);
  std::unique_lock<std::timed_mutex> lock(session.context_mutex, deadline);
  if (!lock.owns_lock()) return false;
  repository.failed_polls_when_asked = failed_polls;
  return HoldContext(session, context, deadline, true, lock, deferral);
}

absl::Status FeatureHubProvider::Core::SetContext(
    const openfeature::EvaluationContext& ctx) {
  if (config_.client_evaluated) return absl::OkStatus();
  const std::shared_ptr<Session> session = this->session();
  const absl::StatusOr<Attributes> context =
      internal::MapEvaluationContext(ctx);
  if (session == nullptr) {
    if (context.ok() && IsAnothersWhileClosed(*context)) {
      return absl::InvalidArgumentError(kAnotherUser);
    }
    return absl::FailedPreconditionError("the provider is not registered");
  }
  if (!context.ok()) return context.status();
  if (!IsTheUser(*session, *context)) {
    return absl::InvalidArgumentError(kAnotherUser);
  }
  const Clock::time_point deadline =
      Clock::now() + config_.options.wait_for_ready;
  if (AskForContext(*session, *context, deadline)) return absl::OkStatus();
  return absl::DeadlineExceededError(
      "the context's features have not arrived");
}

template <typename T>
std::unique_ptr<ResolutionDetails<T>> FeatureHubProvider::Core::Resolve(
    std::string_view flag, T default_value,
    const openfeature::EvaluationContext& ctx) {
  const auto not_ready = [&default_value](std::string message) {
    return ErrorDetails(std::move(default_value), ErrorCode::kProviderNotReady,
                        std::move(message));
  };
  try {
    const std::shared_ptr<Session> session = this->session();
    if (session == nullptr) {
      const absl::StatusOr<Attributes> context =
          internal::MapEvaluationContext(ctx);
      if (context.ok() && IsAnothersWhileClosed(*context)) {
        return ErrorDetails(std::move(default_value),
                            ErrorCode::kInvalidContext, kAnotherUser);
      }
      return not_ready("the provider is not registered");
    }
    FeatureRepository& repository = *session->repository;
    const Readiness readiness = repository.readiness();
    if (readiness == Readiness::kFailed) {
      return ErrorDetails(std::move(default_value), ErrorCode::kProviderFatal,
                          repository.failure_message());
    }
    const absl::StatusOr<Attributes> context =
        internal::MapEvaluationContext(ctx);
    if (!config_.client_evaluated && context.ok() &&
        !IsTheUser(*session, *context)) {
      return ErrorDetails(std::move(default_value), ErrorCode::kInvalidContext,
                          kAnotherUser);
    }
    if (readiness == Readiness::kNotReady &&
        (config_.client_evaluated || !context.ok() ||
         IsInitialising(*session))) {
      // When polling passively, only a resolution retries a failed request.
      RefreshIfStale(*session, std::chrono::milliseconds(0));
      return not_ready("no features have arrived yet");
    }
    if (!context.ok()) {
      return ErrorDetails(std::move(default_value), ErrorCode::kInvalidContext,
                          std::string(context.status().message()));
    }

    const Clock::time_point deadline =
        Clock::now() + config_.options.wait_for_ready;
    std::optional<Evaluation> evaluation;
    {
      // Listeners are told once the lock is released.
      FeatureRepository::Impl::Deferral deferral(repository.impl());
      std::unique_lock<std::timed_mutex> one_context;
      bool held = true;
      if (!config_.client_evaluated) {
        one_context = std::unique_lock<std::timed_mutex>(session->context_mutex,
                                                         deadline);
        held = one_context.owns_lock() &&
               HoldContext(*session, *context, deadline, false, one_context,
                           deferral);
      }
      if (held) {
        RefreshIfStale(
            *session,
            std::max(std::chrono::milliseconds(0),
                     std::chrono::duration_cast<std::chrono::milliseconds>(
                         deadline - Clock::now())));
        evaluation = repository.impl().Evaluate(flag, *context,
                                                config_.options.interceptors);
      }
    }
    if (!evaluation) {
      return not_ready("the features for this context have not arrived");
    }
    return ResolveFromEvaluation(flag, std::move(default_value), *evaluation);
  } catch (const std::exception& e) {
    return ErrorDetails(std::move(default_value), ErrorCode::kGeneral,
                        e.what());
  } catch (...) {
    return ErrorDetails(std::move(default_value), ErrorCode::kGeneral,
                        "an unknown exception was thrown");
  }
}

FeatureHubProvider::FeatureHubProvider(std::shared_ptr<Core> core)
    : core_(std::move(core)) {}

FeatureHubProvider::~FeatureHubProvider() { core_->Shutdown(); }

absl::StatusOr<std::shared_ptr<FeatureHubProvider>> FeatureHubProvider::Create(
    ProviderOptions options) {
  absl::StatusOr<internal::Config> config =
      internal::ResolveConfig(std::move(options));
  if (!config.ok()) return config.status();
  return std::shared_ptr<FeatureHubProvider>(
      new FeatureHubProvider(std::make_shared<Core>(*std::move(config))));
}

openfeature::Metadata FeatureHubProvider::GetMetadata() const {
  return {"FeatureHub"};
}

absl::Status FeatureHubProvider::Init(
    const openfeature::EvaluationContext& ctx) {
  try {
    return core_->Init(ctx);
  } catch (const std::exception& e) {
    return absl::InternalError(e.what());
  }
}

absl::Status FeatureHubProvider::Shutdown() {
  core_->Shutdown();
  return absl::OkStatus();
}

absl::StatusOr<std::unique_ptr<openfeature::BoolResolutionDetails>>
FeatureHubProvider::GetBooleanEvaluation(
    std::string_view flag, bool default_value,
    const openfeature::EvaluationContext& ctx) {
  return core_->Resolve<bool>(flag, default_value, ctx);
}

absl::StatusOr<std::unique_ptr<openfeature::StringResolutionDetails>>
FeatureHubProvider::GetStringEvaluation(
    std::string_view flag, std::string_view default_value,
    const openfeature::EvaluationContext& ctx) {
  return core_->Resolve<std::string>(flag, std::string(default_value), ctx);
}

absl::StatusOr<std::unique_ptr<openfeature::IntResolutionDetails>>
FeatureHubProvider::GetIntegerEvaluation(
    std::string_view flag, int64_t default_value,
    const openfeature::EvaluationContext& ctx) {
  return core_->Resolve<int64_t>(flag, default_value, ctx);
}

absl::StatusOr<std::unique_ptr<openfeature::DoubleResolutionDetails>>
FeatureHubProvider::GetDoubleEvaluation(
    std::string_view flag, double default_value,
    const openfeature::EvaluationContext& ctx) {
  return core_->Resolve<double>(flag, default_value, ctx);
}

absl::StatusOr<std::unique_ptr<openfeature::ObjectResolutionDetails>>
FeatureHubProvider::GetObjectEvaluation(
    std::string_view flag, openfeature::Value default_value,
    const openfeature::EvaluationContext& ctx) {
  return core_->Resolve<Value>(flag, std::move(default_value), ctx);
}

int FeatureHubProvider::AddEventListener(EventListener listener) {
  return core_->AddEventListener(std::move(listener));
}

void FeatureHubProvider::RemoveEventListener(int id) {
  core_->RemoveEventListener(id);
}

bool FeatureHubProvider::IsReady() const {
  const auto repository = core_->repository();
  if (repository == nullptr) return false;
  const Readiness readiness = repository->readiness();
  return readiness == Readiness::kReady || readiness == Readiness::kStale;
}

bool FeatureHubProvider::connection_failed() const {
  const auto repository = core_->repository();
  return repository != nullptr && repository->connection_failed();
}

bool FeatureHubProvider::environment_stale() const {
  const auto repository = core_->repository();
  return repository != nullptr && repository->environment_stale();
}

int FeatureHubProvider::AddConnectionEventListener(
    FeatureRepository::ConnectionEventListener listener) {
  return core_->AddConnectionEventListener(std::move(listener));
}

void FeatureHubProvider::RemoveConnectionEventListener(int id) {
  core_->RemoveConnectionEventListener(id);
}

absl::Status FeatureHubProvider::SetContext(
    const openfeature::EvaluationContext& ctx) {
  return core_->SetContext(ctx);
}

}  // namespace featurehub
