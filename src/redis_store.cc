#include "featurehub/redis_store.h"

#include <hiredis/hiredis.h>
#include <sys/time.h>

#include <algorithm>
#include <exception>
#include <initializer_list>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/strings/str_cat.h"
#include "src/shared_store.h"

namespace featurehub {
namespace {

using internal::SharedBackend;
using internal::Stored;

struct FreeReply {
  void operator()(redisReply* reply) const { freeReplyObject(reply); }
};
struct FreeContext {
  void operator()(redisContext* context) const { redisFree(context); }
};
using Reply = std::unique_ptr<redisReply, FreeReply>;

std::optional<std::string> TextOf(const redisReply& reply) {
  if (reply.type != REDIS_REPLY_STRING) return std::nullopt;
  return std::string(reply.str, reply.len);
}

// What kind of error Redis answered with (WRONGPASS, say). Not its text, which
// can repeat the command it was sent, a password included.
std::string ErrorOf(const redisReply& reply) {
  const std::string_view text(reply.str, reply.len);
  const std::string_view kind = text.substr(0, text.find(' '));
  const bool known =
      !kind.empty() && std::all_of(kind.begin(), kind.end(), [](char c) {
        return c >= 'A' && c <= 'Z';
      });
  return absl::StrCat("Redis answered with an error", known ? ": " : "",
                      known ? kind : "");
}

// The features in <key>, and their SHA in <key>_sha.
class RedisBackend : public SharedBackend {
 public:
  RedisBackend(RedisStoreOptions options, const std::string& key)
      : options_(std::move(options)),
        features_key_(key),
        sha_key_(absl::StrCat(key, "_sha")) {}

  absl::StatusOr<Stored> Read(
      const std::optional<std::string>& last_sha) override {
    absl::StatusOr<Reply> reply = First({"GET", sha_key_});
    if (!reply.ok()) return reply.status();
    Stored stored;
    const std::optional<std::string> sha = TextOf(**reply);
    if (!sha || sha->empty()) return stored;
    if (sha == last_sha) {
      stored.unchanged = true;
      return stored;
    }
    // Together, so that they belong together.
    reply = Command({"MGET", sha_key_, features_key_});
    if (!reply.ok()) return reply.status();
    if ((*reply)->type != REDIS_REPLY_ARRAY || (*reply)->elements != 2) {
      return Fail("an unexpected reply to MGET");
    }
    Fill(TextOf(*(*reply)->element[0]), TextOf(*(*reply)->element[1]), &stored);
    return stored;
  }

  absl::StatusOr<Stored> BeginWrite() override {
    if (const auto reply = First({"WATCH", sha_key_}); !reply.ok()) {
      return reply.status();
    }
    const absl::StatusOr<Reply> sha = Command({"GET", sha_key_});
    if (!sha.ok()) return sha.status();
    const absl::StatusOr<Reply> features = Command({"GET", features_key_});
    if (!features.ok()) return features.status();
    Stored stored;
    Fill(TextOf(**sha), TextOf(**features), &stored);
    return stored;
  }

  absl::StatusOr<Written> Write(const std::string& features,
                                const std::string& sha) override {
    using Arguments = std::initializer_list<std::string_view>;
    for (const Arguments& command :
         {Arguments{"MULTI"}, Arguments{"SET", sha_key_, sha},
          Arguments{"SET", features_key_, features}}) {
      if (const auto reply = Command(command); !reply.ok()) {
        return reply.status();
      }
    }
    const absl::StatusOr<Reply> reply = Command({"EXEC"});
    if (!reply.ok()) return reply.status();
    if ((*reply)->type == REDIS_REPLY_NIL) return Written::kConflict;
    if ((*reply)->type != REDIS_REPLY_ARRAY) {
      return Fail("an unexpected reply to EXEC");
    }
    for (size_t i = 0; i < (*reply)->elements; ++i) {
      const redisReply& set = *(*reply)->element[i];
      if (set.type == REDIS_REPLY_ERROR) {
        return Fail(ErrorOf(set));
      }
    }
    return Written::kYes;
  }

  absl::Status Abandon() override { return Command({"UNWATCH"}).status(); }

  bool used_old_connection() const override { return used_old_connection_; }

 private:
  static void Fill(std::optional<std::string> sha,
                   const std::optional<std::string>& features, Stored* stored) {
    // A SHA can outlive its features.
    if (!sha || sha->empty() || !features) return;
    stored->sha = *std::move(sha);
    stored->features = internal::ParseStored(*features);
  }

  absl::Status Fail(std::string_view message) {
    context_.reset();
    return absl::UnavailableError(message);
  }

  // The first command of an operation: connects if need be.
  absl::StatusOr<Reply> First(std::initializer_list<std::string_view> command) {
    used_old_connection_ = context_ != nullptr;
    if (context_ == nullptr) {
      if (absl::Status status = Connect(); !status.ok()) return status;
    }
    return Command(command);
  }

  absl::Status Connect() {
    const auto milliseconds = options_.timeout.count();
    timeval timeout{};
    timeout.tv_sec = static_cast<decltype(timeout.tv_sec)>(milliseconds / 1000);
    timeout.tv_usec =
        static_cast<decltype(timeout.tv_usec)>(milliseconds % 1000 * 1000);
    if (options_.connect) {
      // The application's code, on the store's own thread.
      try {
        context_.reset(options_.connect());
      } catch (const std::exception& e) {
        return Fail(absl::StrCat("the connect hook threw: ", e.what()));
      } catch (...) {
        return Fail("the connect hook threw an exception");
      }
    } else {
      context_.reset(redisConnectWithTimeout(options_.host.c_str(),
                                             options_.port, timeout));
    }
    if (context_ == nullptr) return Fail("could not connect");
    if (context_->err != 0) return Fail(std::string(context_->errstr));
    redisSetTimeout(context_.get(), timeout);
    if (!options_.password.empty()) {
      const auto reply =
          options_.username.empty()
              ? Command({"AUTH", options_.password})
              : Command({"AUTH", options_.username, options_.password});
      if (!reply.ok()) return reply.status();
    }
    if (options_.database != 0) {
      return Command({"SELECT", absl::StrCat(options_.database)}).status();
    }
    return absl::OkStatus();
  }

  absl::StatusOr<Reply> Command(
      std::initializer_list<std::string_view> arguments) {
    std::vector<const char*> data;
    std::vector<size_t> sizes;
    for (const std::string_view argument : arguments) {
      data.push_back(argument.data());
      sizes.push_back(argument.size());
    }
    if (context_ == nullptr) return Fail("not connected");
    Reply reply(static_cast<redisReply*>(
        redisCommandArgv(context_.get(), static_cast<int>(data.size()),
                         data.data(), sizes.data())));
    if (reply == nullptr) return Fail(std::string(context_->errstr));
    if (reply->type == REDIS_REPLY_ERROR) {
      return Fail(ErrorOf(*reply));
    }
    return reply;
  }

  const RedisStoreOptions options_;
  const std::string features_key_;
  const std::string sha_key_;
  std::unique_ptr<redisContext, FreeContext> context_;
  bool used_old_connection_ = false;
};

}  // namespace

absl::StatusOr<std::shared_ptr<RedisFeatureStore>> RedisFeatureStore::Create(
    RedisStoreOptions options) {
  internal::SharedStoreOptions shared{"Redis", options.prefix, options.backoff,
                                      options.retry_update_count,
                                      options.refresh_interval};
  if (absl::Status status = internal::CheckSharedStoreOptions(shared);
      !status.ok()) {
    return status;
  }
  if (options.timeout.count() <= 0) {
    return absl::InvalidArgumentError("timeout must be more than 0");
  }
  return std::shared_ptr<RedisFeatureStore>(
      new RedisFeatureStore(std::make_unique<internal::SharedStore>(
          std::move(shared),
          [options = std::move(options)](const std::string& key)
              -> absl::StatusOr<std::unique_ptr<SharedBackend>> {
            return std::make_unique<RedisBackend>(options, key);
          })));
}

RedisFeatureStore::RedisFeatureStore(
    std::unique_ptr<internal::SharedStore> store)
    : store_(std::move(store)) {}
RedisFeatureStore::~RedisFeatureStore() = default;

absl::Status RedisFeatureStore::Attach(const FeatureStoreTarget& target) {
  return store_->Attach(target);
}
void RedisFeatureStore::Close() { store_->Close(); }
bool RedisFeatureStore::connected() const { return store_->connected(); }

}  // namespace featurehub
