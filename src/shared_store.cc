#include "src/shared_store.h"

#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <deque>
#include <initializer_list>
#include <map>
#include <set>

#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "src/hash.h"
#include "src/js.h"
#include "src/repository_impl.h"

namespace featurehub::internal {
namespace {

using nlohmann::json;
using std::chrono::milliseconds;
using Clock = std::chrono::steady_clock;
using Features = std::vector<json>;

std::string Text(const json& object, const char* name) {
  const auto it = object.find(name);
  return it != object.end() && it->is_string() ? it->get<std::string>() : "";
}

std::string IdOf(const json& feature) { return Text(feature, "id"); }

// -1, lower than any version, if there is none.
int64_t VersionOf(const json& feature) {
  const auto it = feature.find("version");
  if (it == feature.end() || !it->is_number()) return -1;
  if (it->is_number_integer()) return it->get<int64_t>();
  const double version = std::trunc(it->get<double>());
  return std::fabs(version) < 9.2e18 ? static_cast<int64_t>(version) : -1;
}

// One the repository would take, with the id that merging goes by.
bool IsFeature(const json& value) {
  if (!value.is_object() || IdOf(value).empty() || Text(value, "key").empty() ||
      Text(value, "type").empty()) {
    return false;
  }
  const auto version = value.find("version");
  return version != value.end() && version->is_number();
}

Features ValidFeatures(const json& list) {
  Features features;
  for (const json& value : list) {
    if (IsFeature(value)) features.push_back(value);
  }
  return features;
}

// A feature made again with the same key has another id, and is another one.
bool IsSame(const json& feature, const json& deleted) {
  const std::string id = IdOf(deleted);
  return id.empty() ? Text(feature, "key") == Text(deleted, "key")
                    : IdOf(feature) == id;
}

// `base` with the features of `incoming` that it lacks, or has an older version
// of.
Features Merge(const Features& incoming, Features base) {
  std::map<std::string, size_t> positions;
  for (size_t i = 0; i < base.size(); ++i) positions[IdOf(base[i])] = i;
  for (const json& feature : incoming) {
    const auto [it, added] = positions.emplace(IdOf(feature), base.size());
    if (added) {
      base.push_back(feature);
    } else if (VersionOf(feature) > VersionOf(base[it->second])) {
      base[it->second] = feature;
    }
  }
  return base;
}

// `feature` in place of its older copy, or one from before a rename, if any.
void Put(const json& feature, Features* features) {
  for (json& held : *features) {
    if (IdOf(held) != IdOf(feature)) continue;
    if (VersionOf(feature) >= VersionOf(held)) held = feature;
    return;
  }
  features->push_back(feature);
}

// FeatureHub's full set with the newer versions of its features that this
// process has, as the repository keeps those. Not of one it has renamed.
Features KeepNewer(Features set, const Features& known) {
  std::map<std::string, const json*> by_id;
  for (const json& feature : known) by_id[IdOf(feature)] = &feature;
  for (json& feature : set) {
    const auto it = by_id.find(IdOf(feature));
    if (it != by_id.end() && Text(*it->second, "key") == Text(feature, "key") &&
        VersionOf(*it->second) > VersionOf(feature)) {
      feature = *it->second;
    }
  }
  return set;
}

template <typename Predicate>
void EraseIf(Features* features, Predicate predicate) {
  features->erase(std::remove_if(features->begin(), features->end(), predicate),
                  features->end());
}

std::set<std::string> IdsOf(const Features& features) {
  std::set<std::string> ids;
  for (const json& feature : features) ids.insert(IdOf(feature));
  return ids;
}

}  // namespace

std::string ShaOfVersions(
    std::vector<std::pair<std::string, int64_t>> versions) {
  std::sort(versions.begin(), versions.end(), [](const auto& a, const auto& b) {
    return CompareUtf16(a.first, b.first) < 0;
  });
  return Sha256Hex(absl::StrJoin(versions, "|", absl::PairFormatter(":")));
}

std::string FeaturesSha(const std::vector<json>& features) {
  std::vector<std::pair<std::string, int64_t>> versions;
  versions.reserve(features.size());
  for (const json& feature : features) {
    versions.emplace_back(IdOf(feature), VersionOf(feature));
  }
  return ShaOfVersions(std::move(versions));
}

std::optional<std::vector<json>> ParseStored(std::string_view text) {
  const std::optional<json> list = ParseJson(text);
  if (!list || !list->is_array()) return std::nullopt;
  Features features = ValidFeatures(*list);
  if (features.empty() && !list->empty()) return std::nullopt;
  return features;
}

absl::Status CheckSharedStoreOptions(const SharedStoreOptions& options) {
  if (options.refresh_interval && options.refresh_interval->count() <= 0) {
    return absl::InvalidArgumentError("refresh_interval must be more than 0");
  }
  if (options.backoff.count() < 0) {
    return absl::InvalidArgumentError("backoff cannot be negative");
  }
  if (options.retry_update_count < 1) {
    return absl::InvalidArgumentError("retry_update_count must be at least 1");
  }
  return absl::OkStatus();
}

// Follows the repository, and does everything with the backend on one thread,
// so that updates are written in the order they arrived.
class SharedStore::Worker {
 public:
  Worker(const SharedStoreOptions& options, const FeatureStoreTarget& target,
         std::unique_ptr<SharedBackend> backend)
      : options_(options),
        read_only_(target.read_only),
        interval_(std::min<milliseconds>(
            options.refresh_interval.value_or(
                read_only_ ? milliseconds(std::chrono::seconds(5))
                           : milliseconds(std::chrono::minutes(5))),
            std::chrono::hours(24 * 365))),
        repository_(target.repository),
        log_(target.log),
        backend_(std::move(backend)) {}

  // Before anything is read: FeatureHub can answer first, and when streaming it
  // only sends its full set once.
  static void Follow(const std::shared_ptr<Worker>& worker) {
    if (worker->read_only_) return;
    worker->listener_ = worker->repository_->impl().AddRawUpdateListener(
        [weak = std::weak_ptr<Worker>(worker)](const RawUpdate& update) {
          if (const auto worker = weak.lock()) worker->Queue(update);
        },
        &worker->handled_);
  }

  void Run() {
    // Writing to a connection the server has closed must not end the process.
    sigset_t pipe;
    sigemptyset(&pipe);
    sigaddset(&pipe, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe, nullptr);

    Refresh();
    std::unique_lock<std::mutex> lock(mutex_);
    started_ = true;
    changed_.notify_all();
    Clock::time_point next_refresh = Clock::now() + Interval();
    while (!closed_) {
      if (!queue_.empty()) {
        const RawUpdate update = std::move(queue_.front());
        queue_.pop_front();
        lock.unlock();
        Handle(update);
        lock.lock();
      } else if (Clock::now() >= next_refresh) {
        lock.unlock();
        Refresh();
        lock.lock();
        next_refresh = Clock::now() + Interval();
      } else {
        changed_.wait_until(lock, next_refresh);
      }
    }
    connected_ = false;
  }

  void WaitUntilStarted(milliseconds max_wait) {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait_for(lock, max_wait, [this] { return started_ || closed_; });
  }

  void Close() {
    if (listener_) repository_->impl().RemoveRawUpdateListener(*listener_);
    listener_.reset();
    const std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    queue_.clear();
    changed_.notify_all();
  }

  bool connected() const { return connected_; }

 private:
  // Called with the repository locked.
  void Queue(const RawUpdate& update) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) return;
    queue_.push_back(update);
    changed_.notify_all();
  }

  // Whether FeatureHub's full set could not be written, and this process has
  // never seen any features in the store, not even as it tried: writing them
  // cannot bring back one that was deleted. One that is too large waits for a
  // change.
  bool IsUnfilled() const {
    return known_ && !last_ && !found_ && !too_large_;
  }

  // A store that could not be used at the start is tried again sooner.
  milliseconds Interval() const {
    return (read_once_ && !first_write_pending_ && !IsUnfilled()) || read_only_
               ? interval_
               : std::min<milliseconds>(interval_, std::chrono::seconds(10));
  }

  void Connected(const absl::Status& status) {
    const bool was = connected_.exchange(status.ok());
    if (!status.ok() && (was || !failure_logged_)) {
      failure_logged_ = true;
      log_(LogLevel::kError, absl::StrCat("the ", options_.name,
                                          " store failed, and will be tried "
                                          "again: ",
                                          status.message()));
    }
    if (status.ok()) failure_logged_ = false;
  }

  template <typename Read>
  absl::StatusOr<Stored> Try(Read read) {
    absl::StatusOr<Stored> stored = read();
    if (!stored.ok() && backend_->used_old_connection()) stored = read();
    Connected(stored.ok() ? absl::OkStatus() : stored.status());
    return stored;
  }

  // Loads what other processes have written. Once the store has had features it
  // never writes: a process that was cut off may hold some that have been
  // deleted since.
  void Refresh() {
    const absl::StatusOr<Stored> stored =
        Try([this] { return backend_->Read(last_sha_); });
    if (!stored.ok()) return;
    read_once_ = true;
    if (first_write_pending_) {
      // The stored features are not loaded until FeatureHub's are there.
      if (!too_large_ && WriteFirstSet()) Refresh();
      return;
    }
    std::vector<RawUpdate> early;
    early.swap(early_);

    if (stored->features) {
      if (read_only_) {
        repository_->impl().ReplaceWithStored(*stored->features);
        last_sha_ = stored->sha;
      } else {
        last_ = stored->features;
        // Not over an update that has not been written yet: writing it finds
        // whether these have anything the repository lacks.
        if (early.empty()) Load(*stored);
      }
    }
    if (early.empty()) {
      {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!queue_.empty()) return;  // writing it writes everything
        settled_ = true;  // there was nothing to write
      }
      if (!stored->features && IsUnfilled() && Write(*known_, [](const json&) {
            return false;
          }, [](const json&) {})) {
        Refresh();
      }
      return;
    }
    for (const RawUpdate& update : early) Apply(update);
    if (!repository_has_set_) Refresh();
  }

  void Load(const Stored& stored) {
    ForgetWritten(*stored.features);
    Features features = *stored.features;
    EraseIf(&features, [this](const json& f) { return IsUnremoved(f); });
    features = Merge(unwritten_, std::move(features));
    Features known = AsSent(features);
    if (!repository_->impl().NotifyStored(WithoutReplaced(known, features),
                                          handled_)) {
      return;
    }
    last_sha_ = stored.sha;
    found_.reset();
    known_ = std::move(known);
    repository_has_set_ = true;
    settled_ = true;
  }

  void Handle(const RawUpdate& update) {
    handled_ = update.number;
    if (read_once_) {
      Apply(update);
      // A process that is starting waits for the stored features, which could
      // not be loaded before this was written.
      if (!repository_has_set_) Refresh();
      return;
    }
    // Nothing has been read yet. Keep what FeatureHub has sent, in short.
    if (update.kind == RawUpdate::Kind::kFeatures) {
      Features before;
      for (const RawUpdate& earlier : early_) {
        if (earlier.kind == RawUpdate::Kind::kFeatures) {
          before = earlier.payload.get<Features>();
        } else if (earlier.kind == RawUpdate::Kind::kDelete) {
          EraseIf(&before,
                  [&](const json& f) { return IsSame(f, earlier.payload); });
        } else if (IsFeature(earlier.payload)) {
          Put(earlier.payload, &before);
        }
      }
      early_ = {update};
      early_[0].payload = KeepNewer(ValidFeatures(update.payload), before);
    } else if (!early_.empty() &&
               early_[0].kind == RawUpdate::Kind::kFeatures) {
      Features set = early_[0].payload.get<Features>();
      if (update.kind == RawUpdate::Kind::kDelete) {
        EraseIf(&set,
                [&](const json& f) { return IsSame(f, update.payload); });
      } else if (IsFeature(update.payload)) {
        Put(update.payload, &set);
      }
      early_[0].payload = std::move(set);
    } else {
      early_.push_back(update);
    }
    Refresh();
  }

  // Writes one of FeatureHub's updates.
  void Apply(const RawUpdate& update) {
    // Until there is a full set, the single features are what it has.
    std::optional<Features> known_before = known_;
    if (!known_before) {
      known_before.emplace();
      for (const auto& [id, feature] : sent_) known_before->push_back(feature);
    }
    Features incoming;
    std::function<bool(const json&)> is_removed = [](const json&) {
      return false;
    };
    // The ids an update removes, with the highest version seen.
    std::map<std::string, int64_t> removed;
    const auto note = [&removed](const json& feature) {
      const auto [it, added] =
          removed.emplace(IdOf(feature), VersionOf(feature));
      if (!added) it->second = std::max(it->second, VersionOf(feature));
    };

    switch (update.kind) {
      case RawUpdate::Kind::kFeatures: {
        incoming = KeepNewer(ValidFeatures(update.payload), *known_before);
        known_ = incoming;
        sent_.clear();
        for (const json& feature : incoming) sent_[IdOf(feature)] = feature;
        repository_has_set_ = true;
        unwritten_.clear();
        // What this process last saw there that the set leaves out no longer
        // exists. What another process has added since is kept.
        const std::set<std::string> ids = IdsOf(incoming);
        std::set<std::string> gone = IdsOf(last_.value_or(Features()));
        for (const std::string& id : ids) gone.erase(id);
        // Nor does one it had from FeatureHub and could not write, though
        // another process has stored it since. A newer one was made again.
        std::map<std::string, int64_t> unseen;
        const std::set<std::string> last_ids = IdsOf(last_.value_or(Features()));
        for (const json& feature : *known_before) {
          const std::string id = IdOf(feature);
          if (ids.count(id) == 0 && last_ids.count(id) == 0) {
            unseen[id] = VersionOf(feature);
          }
        }
        is_removed = [gone, unseen](const json& f) {
          const std::string id = IdOf(f);
          const auto it = unseen.find(id);
          return gone.count(id) > 0 ||
                 (it != unseen.end() && VersionOf(f) <= it->second);
        };
        for (const std::optional<Features>* const seen :
             std::initializer_list<const std::optional<Features>*>{
                 &last_, &known_before}) {
          for (const json& feature : seen->value_or(Features())) {
            if (ids.count(IdOf(feature)) == 0) note(feature);
          }
        }
        break;
      }
      case RawUpdate::Kind::kFeature:
        if (!IsFeature(update.payload)) return;
        incoming = {update.payload};
        if (json& sent = sent_[IdOf(update.payload)];
            sent.is_null() || VersionOf(update.payload) >= VersionOf(sent)) {
          sent = update.payload;
        }
        if (known_) known_ = AsSent(Merge(incoming, *std::move(known_)));
        break;
      case RawUpdate::Kind::kDelete:
        is_removed = [&update](const json& f) {
          return IsSame(f, update.payload);
        };
        if (known_) EraseIf(&*known_, is_removed);
        for (auto it = sent_.begin(); it != sent_.end();) {
          it = is_removed(it->second) ? sent_.erase(it) : std::next(it);
        }
        EraseIf(&unwritten_, is_removed);
        for (const std::optional<Features>* const seen :
             std::initializer_list<const std::optional<Features>*>{
                 &last_, &found_, &known_before}) {
          for (const json& feature : seen->value_or(Features())) {
            if (is_removed(feature)) note(feature);
          }
        }
        break;
    }
    for (const json& feature : incoming) unremoved_.erase(IdOf(feature));

    if (first_write_pending_ ||
        (update.kind == RawUpdate::Kind::kFeatures && !settled_)) {
      first_write_pending_ = true;
      Unremove(removed);
      WriteFirstSet();
      return;
    }
    if (Write(incoming, is_removed, note)) return;
    // Until these are written, a refresh must not undo them.
    unwritten_ = Merge(incoming, std::move(unwritten_));
    Unremove(removed);
  }

  void Unremove(const std::map<std::string, int64_t>& removed) {
    for (const auto& [id, version] : removed) {
      const auto [it, added] = unremoved_.emplace(id, version);
      if (!added) it->second = std::max(it->second, version);
    }
  }

  // FeatureHub's first full set came before this store's features were loaded.
  // It is written, with what has followed, before anything is: until then it
  // is tried again at each update and refresh. What was there when the store
  // was first read and is not in it no longer exists.
  bool WriteFirstSet() {
    const Features set = *known_;
    const std::set<std::string> ids = IdsOf(set);
    std::set<std::string> gone = IdsOf(last_.value_or(Features()));
    for (const std::string& id : ids) gone.erase(id);
    const auto is_gone = [&gone](const json& f) {
      return gone.count(IdOf(f)) > 0;
    };
    if (!Write(set, is_gone, [](const json&) {})) return false;
    first_write_pending_ = false;
    settled_ = true;
    return true;
  }

  // Tries until it succeeds, as another process can write at the same time, or
  // the connection drop. Returns whether the store now has the update.
  bool Write(const Features& incoming,
             const std::function<bool(const json&)>& is_removed,
             const std::function<void(const json&)>& note) {
    std::string error = "other processes keep writing";
    too_large_ = false;
    for (int attempt = 0; attempt < options_.retry_update_count; ++attempt) {
      if (attempt > 0 && !WaitBackoff()) return false;
      absl::StatusOr<Stored> stored =
          Try([this] { return backend_->BeginWrite(); });
      if (!stored.ok()) {
        error = stored.status().message();
        continue;
      }
      if (stored->features) {
        found_ = stored->features;
        for (const json& feature : *stored->features) {
          if (is_removed(feature)) note(feature);
        }
      }
      std::optional<Features> base = std::move(stored->features);
      const bool is_stored = base.has_value();
      if (!base && found_) {
        // Emptied since: as it was, and never older versions than it had.
        base = AsSent(Merge(unwritten_, *found_));
      } else if (!base) {
        base = known_ ? known_ : last_;
      }
      if (!base) {
        // Never a lone feature as the whole set: a process that starts later
        // would take it for every feature.
        Connected(backend_->Abandon());
        return false;
      }
      Features kept = *std::move(base);
      EraseIf(&kept, [&](const json& f) {
        return is_removed(f) || IsUnremoved(f);
      });
      const Features features = Merge(incoming, std::move(kept));
      const std::string sha = FeaturesSha(features);
      if (is_stored && stored->sha == sha) {
        Connected(backend_->Abandon());
        Remember(features, sha);
        return true;
      }
      const absl::StatusOr<SharedBackend::Written> written =
          backend_->Write(DumpJson(features), sha);
      if (!written.ok()) {
        Connected(written.status());
        error = written.status().message();
      } else if (*written == SharedBackend::Written::kYes) {
        Remember(features, sha);
        return true;
      } else if (*written == SharedBackend::Written::kTooLarge) {
        error = "the features are too large for it";
        too_large_ = true;
        break;
      }
    }
    log_(LogLevel::kError, absl::StrCat("gave up writing features to the ",
                                        options_.name, " store: ", error));
    return false;
  }

  void Remember(const Features& features, const std::string& sha) {
    // They may include another process's, which the repository lacks: then the
    // next refresh has to load them.
    if (ShaOfVersions(repository_->impl().IdsAndVersions()) == sha) {
      last_sha_ = sha;
    } else {
      last_sha_.reset();
    }
    last_ = features;
    found_.reset();
    ForgetWritten(features);
    unremoved_.clear();
    // Without what other processes have removed, and with what they have added:
    // it is what to write again if the store loses it.
    known_ = AsSent(Merge(unwritten_, features));
  }

  // A stored copy can be from before a feature was renamed, or its type
  // changed, which gives it no new version: FeatureHub's own is kept then.
  Features AsSent(Features features) const {
    for (json& feature : features) {
      const auto it = sent_.find(IdOf(feature));
      if (it != sent_.end() && VersionOf(it->second) == VersionOf(feature)) {
        feature = it->second;
      }
    }
    return features;
  }

  // `known`, which is `stored` as FeatureHub sent it, without what is stored
  // under a key that FeatureHub has since given to another feature.
  static json WithoutReplaced(const Features& known, const Features& stored) {
    const auto is_renamed = [&](size_t i) {
      return Text(known[i], "key") != Text(stored[i], "key");
    };
    std::set<std::string> taken;
    for (size_t i = 0; i < known.size(); ++i) {
      if (is_renamed(i)) taken.insert(Text(known[i], "key"));
    }
    json kept = json::array();
    for (size_t i = 0; i < known.size(); ++i) {
      if (is_renamed(i) || taken.count(Text(known[i], "key")) == 0) {
        kept.push_back(known[i]);
      }
    }
    return kept;
  }

  void ForgetWritten(const Features& stored) {
    if (unwritten_.empty()) return;
    std::map<std::string, int64_t> versions;
    for (const json& f : stored) versions[IdOf(f)] = VersionOf(f);
    EraseIf(&unwritten_, [&versions](const json& f) {
      const auto it = versions.find(IdOf(f));
      return it != versions.end() && it->second >= VersionOf(f);
    });
  }

  // A newer copy than the one that was to be removed has been made again.
  bool IsUnremoved(const json& feature) const {
    const auto it = unremoved_.find(IdOf(feature));
    return it != unremoved_.end() && VersionOf(feature) <= it->second;
  }

  // False if the store was closed meanwhile.
  bool WaitBackoff() {
    std::unique_lock<std::mutex> lock(mutex_);
    return !changed_.wait_for(lock, options_.backoff,
                              [this] { return closed_; });
  }

  const SharedStoreOptions options_;
  const bool read_only_;
  const milliseconds interval_;
  const std::shared_ptr<FeatureRepository> repository_;
  const LogHandler log_;
  const std::unique_ptr<SharedBackend> backend_;
  std::optional<int> listener_;
  std::atomic<bool> connected_{false};

  std::mutex mutex_;
  std::condition_variable changed_;
  std::deque<RawUpdate> queue_;
  bool started_ = false;
  bool closed_ = false;

  // The rest is used by the worker's thread alone.
  bool failure_logged_ = false;
  uint64_t handled_ = 0;    // the number of the last update taken
  bool read_once_ = false;  // the store has been read
  std::vector<RawUpdate> early_;  // what came before that
  // Whether the stored features have been loaded, or FeatureHub's written; and
  // whether its first full set still has to be written before they are.
  bool settled_ = false;
  bool first_write_pending_ = false;
  bool too_large_ = false;  // the last write was
  // Whether the repository has had a full set, from FeatureHub or this store.
  bool repository_has_set_ = false;
  // Of the features last read or written; none while the repository lacks
  // something the store has.
  std::optional<std::string> last_sha_;
  // Those features: what a full set's missing features are judged against.
  std::optional<Features> last_;
  // What a write that then failed found there, unless it has been loaded since.
  std::optional<Features> found_;
  // The features this process has, whether or not they were written.
  std::optional<Features> known_;
  // The ones FeatureHub has sent this process, by id.
  std::map<std::string, json> sent_;
  // What FeatureHub sent whose write was given up: features, and the ids of
  // removed ones with the version last seen.
  Features unwritten_;
  std::map<std::string, int64_t> unremoved_;
};

SharedStore::SharedStore(SharedStoreOptions options, BackendFactory factory)
    : options_(std::move(options)), factory_(std::move(factory)) {}

SharedStore::~SharedStore() { Close(); }

absl::Status SharedStore::Attach(const FeatureStoreTarget& target) {
  if (target.api_key.empty()) {
    return absl::InvalidArgumentError(
        absl::StrCat("the ", options_.name,
                     " store needs an API key, as it names the environment"));
  }
  if (!target.client_evaluated) {
    return absl::InvalidArgumentError(absl::StrCat(
        "the ", options_.name,
        " store needs a client-evaluated API key: features evaluated for one "
        "context cannot be shared"));
  }
  auto backend =
      factory_(absl::StrCat(options_.prefix, "_", target.environment_id));
  if (!backend.ok()) return backend.status();

  std::shared_ptr<Worker> worker;
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (worker_ != nullptr) {
      return absl::FailedPreconditionError(
          absl::StrCat("the ", options_.name,
                       " store is already used by another provider"));
    }
    worker = std::make_shared<Worker>(options_, target, *std::move(backend));
    Worker::Follow(worker);
    worker_ = worker;
    thread_.Start([worker] { worker->Run(); });
  }
  worker->WaitUntilStarted(target.max_wait);
  return absl::OkStatus();
}

void SharedStore::Close() {
  WorkerThread thread;
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (worker_ == nullptr) return;
    worker_->Close();
    worker_ = nullptr;
    thread = std::move(thread_);
  }
  thread.Stop();
}

bool SharedStore::connected() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return worker_ != nullptr && worker_->connected();
}

}  // namespace featurehub::internal
