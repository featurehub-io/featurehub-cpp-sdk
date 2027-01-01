#include "featurehub/repository.h"

#include <algorithm>
#include <set>
#include <utility>

#include "absl/strings/str_cat.h"
#include "src/context.h"
#include "src/repository_impl.h"

namespace featurehub {
namespace {

bool SameStrategies(const FeatureState& a, const FeatureState& b) {
  const auto same_attribute = [](const StrategyAttribute& x,
                                 const StrategyAttribute& y) {
    return x.conditional == y.conditional && x.field_name == y.field_name &&
           x.type == y.type && x.values == y.values;
  };
  return std::equal(
      a.strategies.begin(), a.strategies.end(), b.strategies.begin(),
      b.strategies.end(),
      [&](const RolloutStrategy& x, const RolloutStrategy& y) {
        return x.id == y.id && x.value == y.value &&
               x.percentage == y.percentage &&
               x.percentage_attributes == y.percentage_attributes &&
               std::equal(x.attributes.begin(), x.attributes.end(),
                          y.attributes.begin(), y.attributes.end(),
                          same_attribute);
      });
}

// A feature's id never changes, so one with the same key and another id is
// another feature: the old one was deleted, and a new one made with its key.
bool Replaces(const FeatureState& incoming, const FeatureState& held,
              bool from_source_full_set) {
  if (from_source_full_set && !incoming.id.empty() && !held.id.empty() &&
      incoming.id != held.id) {
    return true;
  }
  if (incoming.version != held.version) return incoming.version > held.version;
  // At the same version, the context or the source may have changed. Renaming a
  // feature gives it no new version.
  return incoming.value != held.value ||
         incoming.strategy_id != held.strategy_id || incoming.id != held.id ||
         incoming.key != held.key || incoming.type != held.type ||
         incoming.locked != held.locked || !SameStrategies(incoming, held);
}

// Whether to tell listeners that a feature was replaced. Another context's
// value is expected to differ, and is not a change to the feature.
bool IsChange(const FeatureState& now, const FeatureState& before,
              bool same_context) {
  if (&now == &before) return false;
  return now.version != before.version || now.id != before.id ||
         now.type != before.type || now.locked != before.locked ||
         !SameStrategies(now, before) ||
         (same_context && (now.value != before.value ||
                           now.strategy_id != before.strategy_id));
}

// The feature with an id, or end() if there is none or the id is "".
template <typename Features>
auto FindId(Features& features, const std::string& id) {
  return std::find_if(features.begin(), features.end(), [&id](const auto& entry) {
    return !id.empty() && entry.second->id == id;
  });
}

}  // namespace

void FeatureRepository::Impl::SetLog(LogHandler log) { log_ = std::move(log); }

void FeatureRepository::Impl::Log(LogLevel level,
                                  std::string_view message) const {
  if (log_) log_(level, message);
}

void FeatureRepository::Impl::Drain() {
  // A listener may let go of the last reference to its provider.
  const std::shared_ptr<Impl> self = shared_from_this();
  if (dispatcher_.IsDeferred()) return;
  const auto on_error = [this] {
    Log(LogLevel::kError, "a feature listener threw an exception");
  };
  provider_dispatcher_.Drain(on_error);
  if (provider_.drain) provider_.drain();
  dispatcher_.DrainApplications(self, on_error);
}

void FeatureRepository::Impl::SetReadiness(Readiness readiness) {
  if (readiness_ == readiness) return;
  readiness_ = readiness;
  ++readiness_changes_;
  // One that changes again before a listener's turn comes is not told to it.
  const auto if_still_so = [this, change = readiness_changes_](
                               const ReadinessListener& listener) {
    return [this, change, listener = ReadinessListener(listener)](
               Readiness readiness) {
      {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (change != readiness_changes_) return;
      }
      listener(readiness);
    };
  };
  if (provider_.readiness) {
    provider_dispatcher_.Post(
        [tell = if_still_so(provider_.readiness), readiness] {
          tell(readiness);
        });
  }
  for (const auto& [id, listener] : readiness_listeners_) {
    PostTo(id, if_still_so(listener), readiness);
  }
}

bool FeatureRepository::Impl::IsListening(int id) const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return readiness_listeners_.count(id) + connection_listeners_.count(id) +
             features_listeners_.count(id) >
         0;
}

void FeatureRepository::Impl::PostConnectionEvent(ConnectionEvent event) {
  if (provider_.connection) {
    provider_dispatcher_.Post([this, event] { provider_.connection(event); });
  }
  for (const auto& [id, listener] : connection_listeners_) {
    PostTo(id, listener, event);
  }
}

void FeatureRepository::Impl::PostFeaturesChanged(
    std::vector<std::string> keys) {
  if (keys.empty()) return;
  if (provider_.features) {
    provider_dispatcher_.Post([this, keys] { provider_.features(keys); });
  }
  for (const auto& [id, listener] : features_listeners_) {
    PostTo(id, listener, keys);
  }
}

bool FeatureRepository::Impl::ChangeContext(
    const internal::Attributes& attributes, uint64_t* generation) {
  SourceContext context;
  context.attributes = internal::WireAttributes(attributes);
  context.header = internal::ContextHeader(context.attributes);
  context.sha = internal::ContextSha(context.header);
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    const bool same = context.header == context_.header;
    context.generation = context_.generation + (same ? 0 : 1);
    if (generation != nullptr) *generation = context.generation;
    if (same) return false;
    context_ = std::move(context);
    if (StoppedLocked()) {
      // Nothing can be fetched any more: the features held still serve their
      // own context, if this is it.
      KeepHeldContext();
    } else if (!received_features_) {
      // Any single ones were the earlier context's.
      features_.clear();
      held_generation_ = context_.generation;
      held_header_ = context_.header;
    } else if (readiness_ == Readiness::kReady) {
      SetReadiness(Readiness::kStale);
    }
  }
  changed_.notify_all();  // for who waits for the earlier one's
  Drain();
  return true;
}

bool FeatureRepository::Impl::Holds(uint64_t generation) const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return received_features_ && held_generation_ == generation;
}

bool FeatureRepository::Impl::stopped() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return StoppedLocked();
}

bool FeatureRepository::Impl::WaitForFeatures(
    Clock::time_point deadline, std::optional<uint64_t> generation) {
  std::unique_lock<std::mutex> lock(mutex_);
  const auto held = [this, &generation] {
    return received_features_ &&
           held_generation_ == generation.value_or(context_.generation);
  };
  changed_.wait_until(lock, deadline, [this, &held, &generation] {
    return held() || Superseded(generation) || StoppedLocked() || GaveUpLocked() || closed_;
  });
  return held() && !closed_;
}

void FeatureRepository::Impl::GiveUp(uint64_t generation) {
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    given_up_generation_ = generation;
  }
  changed_.notify_all();
}

void FeatureRepository::Impl::TryAgain() {
  const std::lock_guard<std::mutex> lock(mutex_);
  given_up_generation_.reset();
}

bool FeatureRepository::Impl::gave_up() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return GaveUpLocked();
}

bool FeatureRepository::Impl::has_source_set() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return source_generation_.has_value() || only_source_set_;
}

bool FeatureRepository::Impl::HasSourceAnswered() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return source_generation_ == context_.generation;
}

void FeatureRepository::Impl::Close() {
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
  }
  changed_.notify_all();
}

Evaluation FeatureRepository::Impl::Evaluate(
    std::string_view key, const internal::Attributes& context,
    const std::vector<std::shared_ptr<ValueInterceptor>>& interceptors) const {
  std::shared_ptr<const FeatureState> feature;
  Find(key, std::nullopt, &feature);
  return Evaluate(std::move(feature), context, interceptors);
}

bool FeatureRepository::Impl::Find(
    std::string_view key, std::optional<uint64_t> generation,
    std::shared_ptr<const FeatureState>* feature) const {
  const std::lock_guard<std::mutex> lock(mutex_);
  if (generation && *generation != held_generation_) return false;
  const auto it = features_.find(key);
  if (it != features_.end()) *feature = it->second;
  return true;
}

Evaluation FeatureRepository::Impl::Evaluate(
    std::shared_ptr<const FeatureState> found,
    const internal::Attributes& context,
    const std::vector<std::shared_ptr<ValueInterceptor>>& interceptors) {
  Evaluation result;
  if (found == nullptr) return result;
  result.feature = std::move(found);
  const FeatureState& feature = *result.feature;
  for (const auto& interceptor : interceptors) {
    if (interceptor == nullptr ||
        (feature.locked && !interceptor->AllowLockOverride())) {
      continue;
    }
    if (std::optional<nlohmann::json> value = interceptor->Intercept(feature)) {
      result.value = *std::move(value);
      return result;
    }
  }
  if (feature.strategies.empty()) {
    result.value = feature.value;
    result.strategy_id = feature.strategy_id;
    return result;
  }
  const auto match = internal::MatchStrategies(
      feature.strategies, feature.id, context, std::chrono::system_clock::now());
  if (match) {
    result.value = match->strategy->value;
    result.strategy_id = match->strategy->id;
    result.split = match->split;
  } else {
    result.value = feature.value;
  }
  return result;
}

FeatureRepository::FeatureRepository() : impl_(std::make_shared<Impl>()) {}
FeatureRepository::~FeatureRepository() = default;

NotifyResult FeatureRepository::NotifyFeatures(
    const nlohmann::json& features, FeatureSource source,
    std::optional<uint64_t> generation) {
  return impl_->NotifySet(features,
                          source == FeatureSource::kFeatureHub
                              ? Impl::SetKind::kFeatureHub
                              : Impl::SetKind::kStore,
                          generation, std::nullopt);
}

bool FeatureRepository::Impl::NotifyStored(const nlohmann::json& features,
                                           uint64_t number) {
  return NotifySet(features, SetKind::kStore, std::nullopt, number) ==
         NotifyResult::kApplied;
}

void FeatureRepository::Impl::ReplaceWithStored(
    const nlohmann::json& features) {
  NotifySet(features, SetKind::kOnlySource, std::nullopt, std::nullopt);
}

std::vector<std::pair<std::string, int64_t>>
FeatureRepository::Impl::IdsAndVersions() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::pair<std::string, int64_t>> result;
  result.reserve(features_.size());
  for (const auto& [key, feature] : features_) {
    result.emplace_back(feature->id, feature->version);
  }
  return result;
}

int FeatureRepository::Impl::AddRawUpdateListener(RawUpdateListener listener,
                                                  uint64_t* number) {
  const std::lock_guard<std::mutex> lock(mutex_);
  *number = updates_;
  raw_listeners_[next_listener_] = std::move(listener);
  return next_listener_++;
}

void FeatureRepository::Impl::RemoveRawUpdateListener(int id) {
  const std::lock_guard<std::mutex> lock(mutex_);
  raw_listeners_.erase(id);
}

void FeatureRepository::Impl::PublishRaw(RawUpdate::Kind kind,
                                         const nlohmann::json& payload) {
  ++updates_;
  if (raw_listeners_.empty()) return;
  const RawUpdate update{kind, payload, updates_};
  for (const auto& [id, listener] : raw_listeners_) listener(update);
}

// It can be out of date, so a feature is compared with the one held that it
// replaces: the same one, which it may have renamed, and any other one that has
// its key. One that is too old changes neither.
FeatureRepository::Impl::Features FeatureRepository::Impl::MergeStored(
    std::map<std::string, FeatureState> incoming,
    const std::vector<FeatureState>& stored) const {
  Features updated;
  std::set<std::string> kept_ids;
  std::vector<Features::const_iterator> kept;
  if (source_generation_ == context_.generation) {
    // Once FeatureHub has sent its features, a copy under another key than the
    // one held, and no newer, is from before a rename. The one held stays,
    // whatever else the store has under its new key.
    for (const FeatureState& copy : stored) {
      const auto held = FindId(features_, copy.id);
      if (held != features_.end() && held->first != copy.key &&
          copy.version <= held->second->version) {
        updated[held->first] = held->second;
        kept_ids.insert(copy.id);
        kept.push_back(features_.find(copy.key));
      }
    }
    // Such copies are set aside before one is taken for each key.
    if (!kept_ids.empty()) {
      incoming.clear();
      for (const FeatureState& copy : stored) {
        if (kept_ids.count(copy.id) > 0) continue;
        incoming[copy.key] = copy;
        // Ignored, as a kept one has its key, but in the store's set.
        if (updated.count(copy.key) > 0) {
          kept.push_back(FindId(features_, copy.id));
        }
      }
    }
    // One with the same version and another type is out of date too.
    for (const auto& [key, copy] : incoming) {
      const auto held = FindId(features_, copy.id);
      if (held != features_.end() && held->first == key &&
          held->second->version == copy.version &&
          held->second->type != copy.type) {
        updated[key] = held->second;
      }
    }
  }

  std::set<std::string> applied;  // keys
  for (const auto& [key, feature] : incoming) {
    const auto same = FindId(features_, feature.id);
    if (updated.count(key) == 0 &&
        (same == features_.end() || Replaces(feature, *same->second, false))) {
      applied.insert(key);
    }
  }
  // A key is free if the feature that holds it is renamed by this set too.
  // Rejecting one can take a key from another, so this goes on until none is.
  const auto is_free = [&](const FeatureState& holder) {
    return !holder.id.empty() &&
           std::any_of(applied.begin(), applied.end(),
                       [&](const std::string& key) {
                         return key != holder.key &&
                                incoming.at(key).id == holder.id;
                       });
  };
  for (bool rejected = true; rejected;) {
    rejected = false;
    for (auto it = applied.begin(); it != applied.end();) {
      const FeatureState& feature = incoming.at(*it);
      const auto held = features_.find(*it);
      if (held != features_.end() && !Replaces(feature, *held->second, false) &&
          (feature.id == held->second->id || !is_free(*held->second))) {
        it = applied.erase(it);
        rejected = true;
      } else {
        ++it;
      }
    }
  }

  for (const auto& [key, feature] : incoming) {
    if (applied.count(key) > 0) {
      // Copied, as is_free still needs its id.
      updated[key] = std::make_shared<const FeatureState>(feature);
    } else {
      kept.push_back(FindId(features_, feature.id));
      kept.push_back(features_.find(key));
    }
  }
  for (const auto& held : kept) {
    if (held != features_.end() && !is_free(*held->second)) {
      updated.emplace(held->first, held->second);
    }
  }
  return updated;
}

NotifyResult FeatureRepository::Impl::NotifySet(
    const nlohmann::json& features, SetKind kind,
    std::optional<uint64_t> generation, std::optional<uint64_t> after_update) {
  Impl& r = *this;
  if (!features.is_array()) {
    r.Log(LogLevel::kError, "ignored a set of features that is not a list");
    return NotifyResult::kInvalid;
  }
  // A set can hold a key twice, from two environments: the highest version is
  // taken, or the last of those with the same one. A store's is one
  // environment's, and has a feature made again after the one it replaced.
  std::map<std::string, FeatureState> incoming;
  std::vector<FeatureState> stored;  // every one of a store's
  for (const nlohmann::json& json : features) {
    if (auto feature = FeatureState::FromJson(json)) {
      if (kind == SetKind::kStore) stored.push_back(*feature);
      const auto it = incoming.find(feature->key);
      if (it == incoming.end() || kind != SetKind::kFeatureHub ||
          feature->version >= it->second.version) {
        incoming[feature->key] = *std::move(feature);
      }
    } else {
      r.Log(LogLevel::kWarning, "skipped an entry that is not a feature");
    }
  }

  {
    const std::lock_guard<std::mutex> lock(r.mutex_);
    if (r.Superseded(generation) || (after_update && *after_update != updates_)) {
      return NotifyResult::kSuperseded;
    }
    if (kind == SetKind::kFeatureHub) {
      r.PublishRaw(RawUpdate::Kind::kFeatures, features);
    }
    const bool same_context = r.held_generation_ == r.context_.generation;
    Impl::Features updated;
    std::vector<std::string> changed;
    if (kind == SetKind::kStore && same_context) {
      updated = r.MergeStored(std::move(incoming), stored);
    } else {
      for (auto& [key, feature] : incoming) {
        // The set says which key each feature has, so only the same feature
        // under the same key can be too old. The features held for an earlier
        // context are replaced whatever their versions, as are a read-only
        // provider's.
        const auto held = r.features_.find(key);
        updated[key] =
            held != r.features_.end() && same_context &&
                    kind == SetKind::kFeatureHub &&
                    !Replaces(feature, *held->second, true)
                ? held->second
                : std::make_shared<const FeatureState>(std::move(feature));
      }
    }
    for (const auto& [key, feature] : updated) {
      const auto held = r.features_.find(key);
      if (held == r.features_.end() ||
          IsChange(*feature, *held->second, same_context)) {
        changed.push_back(key);
      }
    }
    for (const auto& [key, feature] : r.features_) {
      if (updated.find(key) == updated.end()) changed.push_back(key);
    }
    r.features_ = std::move(updated);

    const bool first = !r.received_features_;
    r.received_features_ = true;
    r.held_generation_ = r.context_.generation;
    r.held_header_ = r.context_.header;
    if (kind == SetKind::kFeatureHub) {
      r.source_generation_ = r.context_.generation;
    }
    if (kind == SetKind::kOnlySource) r.only_source_set_ = true;
    if (!first) r.PostFeaturesChanged(std::move(changed));
    if (r.readiness_ != Readiness::kFailed) {
      const bool stale = r.StoppedLocked();
      // NotReady only becomes Stale by way of Ready.
      if (r.readiness_ == Readiness::kNotReady || !stale) {
        r.SetReadiness(Readiness::kReady);
      }
      if (stale) r.SetReadiness(Readiness::kStale);
    }
  }
  r.changed_.notify_all();
  r.Drain();
  return NotifyResult::kApplied;
}

NotifyResult FeatureRepository::NotifyFeature(
    const nlohmann::json& json, std::optional<uint64_t> generation) {
  Impl& r = *impl_;
  auto feature = FeatureState::FromJson(json);
  if (!feature) {
    r.Log(LogLevel::kWarning, "ignored an update that is not a feature");
    return NotifyResult::kInvalid;
  }
  {
    const std::lock_guard<std::mutex> lock(r.mutex_);
    // While a context change waits for its full set, the features held are
    // another context's: an update must not be mixed in with them.
    if (r.Superseded(generation) ||
        r.held_generation_ != r.context_.generation) {
      return NotifyResult::kSuperseded;
    }
    r.PublishRaw(RawUpdate::Kind::kFeature, json);
    const std::string key = feature->key;
    const auto held = r.features_.find(key);
    const auto same_id = FindId(r.features_, feature->id);
    for (const auto& before : {held, same_id}) {
      if (before != r.features_.end() &&
          !Replaces(*feature, *before->second, false)) {
        return NotifyResult::kApplied;
      }
    }
    std::vector<std::string> changed;
    if (same_id != r.features_.end() && same_id != held) {  // renamed
      changed.push_back(same_id->first);
      r.features_.erase(same_id);
    }
    if (held == r.features_.end() || IsChange(*feature, *held->second, true)) {
      changed.push_back(key);
    }
    r.features_[key] = std::make_shared<const FeatureState>(*std::move(feature));
    if (r.received_features_) r.PostFeaturesChanged(std::move(changed));
  }
  r.Drain();
  return NotifyResult::kApplied;
}

NotifyResult FeatureRepository::NotifyDeleteFeature(
    const nlohmann::json& json, std::optional<uint64_t> generation) {
  Impl& r = *impl_;
  const auto text = [&json](const char* name) -> std::string {
    if (!json.is_object()) return "";
    const auto it = json.find(name);
    return it != json.end() && it->is_string() ? it->get<std::string>() : "";
  };
  const std::string key = text("key");
  const std::string id = text("id");
  if (key.empty() && id.empty()) {
    r.Log(LogLevel::kWarning, "ignored a deletion that does not name a feature");
    return NotifyResult::kInvalid;
  }
  {
    const std::lock_guard<std::mutex> lock(r.mutex_);
    if (r.Superseded(generation) ||
        r.held_generation_ != r.context_.generation) {
      return NotifyResult::kSuperseded;
    }
    r.PublishRaw(RawUpdate::Kind::kDelete, json);
    // By its id, as it may have been renamed since.
    auto it = FindId(r.features_, id);
    if (it == r.features_.end()) {
      it = r.features_.find(key);
      // One with the key and another id was made since.
      if (it == r.features_.end() || (!id.empty() && !it->second->id.empty())) {
        return NotifyResult::kApplied;
      }
    }
    const std::string deleted = it->first;
    r.features_.erase(it);
    if (r.received_features_) r.PostFeaturesChanged({deleted});
  }
  r.Drain();
  return NotifyResult::kApplied;
}

NotifyResult FeatureRepository::NotifyBye(
    std::optional<uint64_t> generation) {
  {
    const std::lock_guard<std::mutex> lock(impl_->mutex_);
    if (impl_->Superseded(generation)) return NotifyResult::kSuperseded;
  }
  impl_->Log(LogLevel::kDebug, "the connection ended, and will be made again");
  return NotifyResult::kApplied;
}

NotifyResult FeatureRepository::NotifyFailure(
    std::string message, std::optional<uint64_t> generation) {
  Impl& r = *impl_;
  {
    const std::lock_guard<std::mutex> lock(r.mutex_);
    if (r.Superseded(generation)) return NotifyResult::kSuperseded;
    if (r.connection_failed_) return NotifyResult::kApplied;
    r.connection_failed_ = true;
    r.KeepHeldContext();
    r.failure_message_ = message;
    if (r.received_features_) {
      r.SetReadiness(Readiness::kStale);
    } else {
      r.SetReadiness(Readiness::kFailed);
    }
    r.PostConnectionEvent(ConnectionEvent::kConnectionFailed);
  }
  r.changed_.notify_all();
  r.Log(LogLevel::kError,
        absl::StrCat("the connection has stopped for good: ", message));
  r.Drain();
  return NotifyResult::kApplied;
}

NotifyResult FeatureRepository::MarkEnvironmentStale(
    std::optional<uint64_t> generation) {
  Impl& r = *impl_;
  {
    const std::lock_guard<std::mutex> lock(r.mutex_);
    if (r.Superseded(generation)) return NotifyResult::kSuperseded;
    if (r.environment_stale_) return NotifyResult::kApplied;
    r.environment_stale_ = true;
    r.KeepHeldContext();
    if (r.readiness_ == Readiness::kReady) r.SetReadiness(Readiness::kStale);
    r.PostConnectionEvent(ConnectionEvent::kEnvironmentStale);
  }
  r.changed_.notify_all();
  r.Log(LogLevel::kWarning,
        "the environment is stale: its features will not be updated again");
  r.Drain();
  return NotifyResult::kApplied;
}

Readiness FeatureRepository::readiness() const {
  const std::lock_guard<std::mutex> lock(impl_->mutex_);
  return impl_->readiness_;
}

bool FeatureRepository::connection_failed() const {
  const std::lock_guard<std::mutex> lock(impl_->mutex_);
  return impl_->connection_failed_;
}

bool FeatureRepository::environment_stale() const {
  const std::lock_guard<std::mutex> lock(impl_->mutex_);
  return impl_->environment_stale_;
}

std::string FeatureRepository::failure_message() const {
  const std::lock_guard<std::mutex> lock(impl_->mutex_);
  return impl_->failure_message_;
}

SourceContext FeatureRepository::CurrentContext() const {
  const std::lock_guard<std::mutex> lock(impl_->mutex_);
  return impl_->context_;
}

int FeatureRepository::AddReadinessListener(ReadinessListener listener) {
  const std::lock_guard<std::mutex> lock(impl_->mutex_);
  impl_->readiness_listeners_[impl_->next_listener_] = std::move(listener);
  return impl_->next_listener_++;
}

int FeatureRepository::AddConnectionEventListener(
    ConnectionEventListener listener) {
  Impl& r = *impl_;
  int id = 0;
  {
    const std::lock_guard<std::mutex> lock(r.mutex_);
    id = r.next_listener_++;
    // An event that has happened is not told again: tell this one now.
    if (r.connection_failed_) {
      r.PostTo(id, listener, ConnectionEvent::kConnectionFailed);
    }
    if (r.environment_stale_) {
      r.PostTo(id, listener, ConnectionEvent::kEnvironmentStale);
    }
    r.connection_listeners_[id] = std::move(listener);
  }
  r.Drain();
  return id;
}

int FeatureRepository::AddFeaturesChangedListener(
    FeaturesChangedListener listener) {
  const std::lock_guard<std::mutex> lock(impl_->mutex_);
  impl_->features_listeners_[impl_->next_listener_] = std::move(listener);
  return impl_->next_listener_++;
}

void FeatureRepository::RemoveListener(int id) {
  // Let go without the lock: one may hold the last reference to a provider.
  decltype(impl_->readiness_listeners_)::node_type readiness;
  decltype(impl_->connection_listeners_)::node_type connection;
  decltype(impl_->features_listeners_)::node_type features;
  const std::lock_guard<std::mutex> lock(impl_->mutex_);
  readiness = impl_->readiness_listeners_.extract(id);
  connection = impl_->connection_listeners_.extract(id);
  features = impl_->features_listeners_.extract(id);
}

}  // namespace featurehub
