# FeatureHub OpenFeature provider for C++

A [FeatureHub](https://featurehub.io) provider for the
[OpenFeature C++ SDK](https://github.com/open-feature/cpp-sdk). Your code reads
features through OpenFeature; there is no separate FeatureHub client API.

- Streaming (server-sent events), active polling and passive polling
- Client-evaluated API keys, for any number of users, and server-evaluated ones,
  for one user
- Rollout strategies evaluated locally, giving the same results as FeatureHub's
  other SDKs
- Change events, interceptors, feature stores, custom transports
- Updating features from code
- Optional Redis and Memcache stores, which share features between processes
- An optional local YAML file, for development and tests

It needs C++17, libcurl 7.68 or later, and Linux or macOS.

## Quick start

```cpp
#include <iostream>

#include "featurehub/provider.h"
#include "openfeature/openfeature_api.h"

int main() {
  featurehub::ProviderOptions options;
  options.edge_url = "https://edge.example.com";
  options.api_key = "default/0f3b.../aBcD*eFgH";

  auto provider = featurehub::FeatureHubProvider::Create(options);
  if (!provider.ok()) {
    std::cerr << provider.status() << "\n";
    return 1;
  }

  auto& api = openfeature::OpenFeatureAPI::GetInstance();
  api.SetProviderAndWait(*provider);  // waits for the first features
  auto client = api.GetClient();

  const auto user = openfeature::EvaluationContext::Builder()
                        .WithTargetingKey("user-1234")
                        .WithAttribute("country", "new_zealand")
                        .Build();
  if (client->GetBooleanValue("new-checkout", false, user)) {
    std::cout << "the new checkout\n";
  }
  api.Shutdown();
}
```

With `FEATUREHUB_EDGE_URL` and `FEATUREHUB_CLIENT_API_KEY` set, `Create()` needs
no options.

## Installing

### CMake

```cmake
include(FetchContent)
FetchContent_Declare(featurehub
  GIT_REPOSITORY https://github.com/featurehub-io/featurehub-cpp-sdk.git
  GIT_TAG main)
FetchContent_MakeAvailable(featurehub)

target_link_libraries(my_app PRIVATE featurehub::openfeature)
# and, for the local YAML file:
target_link_libraries(my_app PRIVATE featurehub::local_yaml)
```

libcurl must be installed (`libcurl4-openssl-dev` on Debian). PCRE2 (its 16-bit
library), Abseil, nlohmann/json and yaml-cpp are used if they are installed, and
downloaded otherwise. The OpenFeature SDK has no CMake build, so its source is
downloaded and built, unless your project already defines the target
`openfeature::sdk`.

Set `FEATUREHUB_LOCAL_YAML` to `OFF` to leave out the YAML library and yaml-cpp.
Set `FEATUREHUB_REDIS` or `FEATUREHUB_MEMCACHE` to `ON`, before
`FetchContent_MakeAvailable`, for `featurehub::redis` (which uses hiredis) or
`featurehub::memcache`.

### Bazel

The OpenFeature SDK is not in the Bazel Central Registry, and overrides only
count in the root module, so your `MODULE.bazel` needs both:

```starlark
bazel_dep(name = "featurehub_openfeature", version = "0.1.0")
git_override(
    module_name = "featurehub_openfeature",
    commit = "...",
    remote = "https://github.com/featurehub-io/featurehub-cpp-sdk.git",
)

bazel_dep(name = "openfeature_cpp_sdk", version = "0.1.5")
git_override(
    module_name = "openfeature_cpp_sdk",
    commit = "bccb1b10bd2e12e2bb070574e48a67b956928c95",
    remote = "https://github.com/open-feature/cpp-sdk.git",
)
```

Depend on `@featurehub_openfeature//:openfeature`. The YAML file and the stores
are `:local_yaml`, `:redis` and `:memcache` in the same package. Build with
`--cxxopt=-std=c++17` or later.

## Which API key

A **client-evaluated** key (it contains a `*`) sends every feature's rollout
strategies to the provider, which evaluates each flag for the context it is read
with. A server that handles requests for many users needs one.

A **server-evaluated** key is for one user, one provider and one context, never
more. FeatureHub evaluates the features for that user, so it suits a process that
acts for one, such as a desktop application. If another user signs in, shut the
provider down and create a new one: the provider refuses another user's context,
with `INVALID_CONTEXT`, and goes on serving its own.

Once a provider is shut down, only registering it again connects it: reading a flag
or calling `SetContext` does not. It is still for the same user. So if you register it
again after that, or because it did not start in time, OpenFeature's global context
needs that user's targeting key, or it fails to start.

The targeting key says who the user is. The first flag you read decides it, or
OpenFeature's global context if that has a targeting key when the provider is
registered. So give the user's targeting key each time you read a flag: without
one the user is anonymous, and the real one is then refused, as is signing in or
out on the same provider.

The user's own attributes can change, such as when they upgrade their plan. Call
`SetContext` with the new ones, which fetches the features again and waits for
them. It also asks again after a failure. Reading a flag with the new attributes
fetches and waits for them too. All this is for a server-evaluated key: with a
client-evaluated one, each flag is evaluated for the context it is read with, and
`SetContext` does nothing.

The provider fetches the features for one set of attributes at a time, in the order
they were asked for, and waits up to `wait_for_ready` for each. So reading a flag, or
`SetContext`, can take longer than `wait_for_ready` if other attributes are being
fetched first. Starting the provider never does.

## Streaming or polling

The provider streams by default, so changes arrive within moments. To poll:

```cpp
options.mode = featurehub::ConnectMode::kActivePolling;
options.poll_interval = std::chrono::seconds(30);
```

| Mode | Behaviour |
|---|---|
| `kStreaming` | A connection stays open, and changes are pushed. |
| `kActivePolling` | Fetches every interval. |
| `kPassivePolling` | Fetches when a flag is read, if the features are older than the interval. |

An interval is at least 5 seconds, or 0 to fetch once and never again. FeatureHub
can ask for a different interval, which then applies. With 0, a request that fails
is not made again, so initialisation fails at once. Initialising the provider again
makes a new one. So does `SetContext`, but only with a server-evaluated key: with a
client-evaluated one it does nothing.

If your process forks, create and register the provider in the child, after the
fork. Its connection, polling and stores run on threads, which a child process
does not inherit: a provider from before the fork would never see another change.

## Configuration

A setting in code wins over the environment.

| Option | Environment variable | Default |
|---|---|---|
| `edge_url` | `FEATUREHUB_EDGE_URL` | |
| `api_key` | `FEATUREHUB_CLIENT_API_KEY`, then `FEATUREHUB_SERVER_API_KEY` | |
| `mode` | `FEATUREHUB_CONNECT_TYPE`: `streaming`, `active`, `passive` | streaming, or active if there is an interval |
| `poll_interval` | `FEATUREHUB_CONNECT_INTERVAL` | |
| `wait_for_ready` | | `10s` |
| `request_timeout` | `FEATUREHUB_POLLING_REQ_TIMEOUT` | `8s` |
| `connect_timeout` | `FEATUREHUB_SSE_CONNECT_TIMEOUT` | `30s` |
| `read_timeout` | `FEATUREHUB_SSE_READ_TIMEOUT` | `6m` |
| `reconnect_policy.network_delay` | `FEATUREHUB_SSE_INITIAL_RETRY_DELAY` | `3s` |
| `reconnect_policy.max_delay` | `FEATUREHUB_SSE_MAX_RETRY_DELAY` | `5m` |
| `reconnect_policy.multiplier` | `FEATUREHUB_SSE_BACKOFF_MULTIPLIER` | `2` |
| `headers`, `proxy`, `configure_curl`, `log` | | |

Durations in the environment are a number and a unit: `500ms`, `30s`, `1.5m`,
`1h`.

`configure_curl` is called with each request's `CURL*` handle, for anything else
libcurl can do:

```cpp
options.configure_curl = [](void* curl) {
  curl_easy_setopt(static_cast<CURL*>(curl), CURLOPT_CAINFO, "/etc/my-ca.pem");
};
```

The SDK's own log messages never have the API key, but libcurl's can. If you turn
on its `CURLOPT_VERBOSE` here, or set a `CURLOPT_DEBUGFUNCTION`, it writes out each
request's full URL, which has the API key, and its headers, which can have the
user's attributes and a proxy's password. A debug function is also given the
features received. The SDK does not change what a handle you have configured
writes, or who can read it: that is your application's responsibility, so keep it
out of your logs.

## Contexts

The targeting key becomes FeatureHub's `userkey`. Attribute names are
case-insensitive. Values can be strings, numbers, booleans, times
(`std::chrono::system_clock::time_point` or `absl::Time`), or lists of those. A
structure, or a type the provider does not know, gives `INVALID_CONTEXT`.

Reading flags with a different user's context each time needs a client-evaluated
key. A server-evaluated key is for [one user](#which-api-key).

## What a resolution returns

| Reason | Meaning |
|---|---|
| `STATIC` | The feature's own value. |
| `TARGETING_MATCH` | A rollout strategy matched. The variant is its id. |
| `SPLIT` | A percentage rollout matched. The variant is its id. |
| `DISABLED` | The feature has no value set, so you get your default. |
| `ERROR` | You get your default, and an error code. |

| Error code | Meaning |
|---|---|
| `PROVIDER_NOT_READY` | No features yet, or not yet for this context. Also if a listener changed the context before the flag could be read. |
| `PROVIDER_FATAL` | FeatureHub rejected the connection before any features arrived. |
| `FLAG_NOT_FOUND` | There is no such feature. |
| `TYPE_MISMATCH` | The feature is of another type, or an integer was asked for and the number is not whole. |
| `PARSE_ERROR` | A JSON feature's value is not valid JSON. |
| `INVALID_CONTEXT` | The context has a value FeatureHub cannot represent, or is another user's and the key is server-evaluated. |

Object flags read `JSON` features whose value is a JSON object. Flag metadata has
the feature's properties, with `featureVersion` and `featureType`.

## Events

The OpenFeature C++ SDK has no provider events yet, so listen on the provider:

```cpp
(*provider)->AddEventListener([](const featurehub::ProviderEvent& event) {
  if (event.type == featurehub::ProviderEventType::kConfigurationChanged) {
    for (const std::string& key : event.flags_changed) { /* ... */ }
  }
});
```

| Event | When |
|---|---|
| `kReady` | The first features arrived. |
| `kError` | They did not arrive within `wait_for_ready`, the only request failed (with a poll interval of 0), or FeatureHub rejected the connection. |
| `kStale` | The connection stopped for good. Flags still resolve, from the last features. |
| `kConfigurationChanged` | Features were added, removed or changed. |

If the first features arrive after `wait_for_ready`, `kReady` follows the
`kError` and flags resolve normally. OpenFeature's own
`client->GetProviderStatus()` cannot follow that, and stays `kError`; use
`provider->IsReady()` for a health check.

If the provider is shut down and registered again, `kReady` is given again once
its features arrive. Read your flags again then: any of them may have changed,
without a `kConfigurationChanged`.

A listener can read flags, call `SetContext`, or shut the provider down and register
it again, itself or by waiting for another thread. Your other listeners wait for it,
but the provider still follows its connection. With a server-evaluated key, a
listener must not wait for a flag to be read with other attributes, on its own
thread or another: it can be called while the attributes are being changed, and that
read waits for the change to finish. It can start such a read.
Once you remove a listener, it is not called again. It can remove itself.
Shutting down waits up to a second for a listener that is still running.

A `log` handler must not wait for another thread that uses the provider: the SDK can
hold a lock when it logs.

## Overriding values

An interceptor can replace a feature's value:

```cpp
class Overrides : public featurehub::ValueInterceptor {
 public:
  std::optional<nlohmann::json> Intercept(
      const featurehub::FeatureState& feature) override {
    if (feature.key == "page-size") return 50;
    return std::nullopt;
  }
  // By default a locked feature is overridden too.
  bool AllowLockOverride() const override { return false; }
};
options.interceptors.push_back(std::make_shared<Overrides>());
```

### From a local YAML file

```yaml
# featurehub-features.yaml, or the file FEATUREHUB_LOCAL_YAML names
flagValues:
  new-checkout: true
  page-size: 25
  welcome-title: Hello
  payment: {provider: acme}
```

```cpp
#include "featurehub/local_yaml.h"

options.stores.push_back(std::make_shared<featurehub::LocalYamlFeatureStore>());
options.interceptors.push_back(
    std::make_shared<featurehub::LocalYamlValueInterceptor>());
```

The interceptor overrides the values of features FeatureHub has. The store
creates the features themselves, so with both, and no Edge URL or API key, the
provider works without FeatureHub.

## Sharing features between processes

With a Redis or Memcache store, the processes that use an environment share its
features. A process starts with the stored features, before FeatureHub answers,
and gets the updates that others write even if its own connection fails.

```cpp
#include "featurehub/redis_store.h"

featurehub::RedisStoreOptions redis;
redis.host = "redis.internal";
redis.password = "...";
auto store = featurehub::RedisFeatureStore::Create(redis);
if (store.ok()) options.stores.push_back(*store);
```

```cpp
#include "featurehub/memcache_store.h"

featurehub::MemcacheStoreOptions memcache;
memcache.host = "memcache.internal";
auto store = featurehub::MemcacheFeatureStore::Create(memcache);
if (store.ok()) options.stores.push_back(*store);
```

- They need a client-evaluated API key: features evaluated for one user cannot be
  shared.
- FeatureHub's other SDKs use the same format, so processes in several languages
  can share a store. Give them all the same `prefix`.
- Updates are written as they arrive. What other processes have written is read
  every 5 minutes, or `refresh_interval`.
- If the server is out of reach, the store logs it, carries on without, and tries
  again.
- Redis Cluster is not supported. For TLS or a Unix socket, `redis.connect`
  returns a connection you have made with hiredis.
- Memcache's largest item, 1 MB unless you raise it with `-I`, has to hold all of
  the features. TLS and SASL are not supported.
- A store works for one registered provider at a time.

### Without connecting to FeatureHub

```cpp
options.read_only = true;
```

A read-only provider gets its features from its Redis or Memcache store alone. It
never connects to FeatureHub and never writes to the store, so in Redis a user
that can only run `GET` and `MGET` is enough. It looks for changes every 5
seconds, or `refresh_interval`.

**Some other process has to keep the store up to date**: one that uses the same
store without `read_only`, for the same environment and prefix. Without one, the
provider is not ready, or keeps the features it last read.

It still needs the client-evaluated `api_key` (or `FEATUREHUB_CLIENT_API_KEY`), in
its full form, `default/<environment id>/<key>`, to find the environment's
features. The key is not sent anywhere.

## Other sources of features

A `FeatureStore` (`featurehub/store.h`) gives the provider features before it
connects. It must notify them with `FeatureSource::kStore`: without that, they
are taken for FeatureHub's. A `transport_factory` (`featurehub/transport.h`) replaces the
connection altogether: a `Transport` gives the features it receives to the
`FeatureRepository`. It must not use `FeatureSource::kStore`, or they are not taken
for your source's answer. If `send_context` is set, it should also give the
`generation` of the context they were fetched for. Features or failures that
arrive after the context has changed are then ignored. Otherwise they would be
taken for the new context's.

If you listen to the repository's readiness, `Readiness::kStale` means there are
features to use, though they may be out of date. Code that waits for the first
features should go on for `kStale` as well as for `kReady`, as it may only be told
`kStale`. (The provider's own events always give `kReady` before
`kStale`.)

The factory is called once each time the provider starts, with a new repository.
If it throws, or returns nothing, the provider fails to start. If it
uses the same connection each time, that has to give its features to the newest
one.

A `Transport` is given the Edge URL and API key. What it logs is your
application's responsibility, and so is the text of its failures and exceptions,
which the SDK logs and can give to event listeners: keep the key, and URLs that
have it, out of them. The same goes for a `FeatureStore` and `redis.connect`.

## Updating features

```cpp
#include "featurehub/feature_updater.h"

auto updater = featurehub::FeatureUpdater::Create();  // or with options
if (updater.ok()) {
  featurehub::FeatureUpdate update;
  update.lock = false;  // a locked feature cannot be changed
  update.value = "Welcome back";
  const auto result = updater->Update("welcome-title", update);
  if (!result.success()) std::cerr << ToString(result.outcome) << "\n";
}
```

The API key's service account needs permission to change values, and to lock or
unlock.

## Not supported

- OpenFeature tracking: the C++ SDK has none.
- Reading features from your own server's snapshot endpoint, and more than one
  API key, which some other FeatureHub SDKs have.
- Windows, which is untested.

`REGEX` conditions follow JavaScript's rules, on PCRE2. A lookbehind of unlimited
length, such as `(?<=a+)`, and inline modifiers such as `(?i:a)` never match.

## Example

[`examples/todo-server`](examples/todo-server) is an HTTP server that evaluates
features for each request's user, so it needs a client-evaluated key:

```shell
cmake -S . -B build && cmake --build build -j 8
FEATUREHUB_EDGE_URL=... FEATUREHUB_CLIENT_API_KEY=... \
  build/examples/todo-server/todo_server
```

## Developing

```shell
cmake -S . -B build
cmake --build build -j 8
ctest --test-dir build -j 8 --output-on-failure
```

Add `-DFEATUREHUB_SANITIZE=address,undefined` or `-DFEATUREHUB_SANITIZE=thread`
for the sanitizers. `bazel test //...` runs the same tests.

CI builds on Linux only. Before pushing, run the same build in Docker, on the
current Ubuntu LTS image:

```shell
scripts/linux-build.sh                     # GCC
scripts/linux-build.sh address,undefined   # Clang, with these sanitizers
scripts/linux-build.sh thread
```

The behaviour is specified in
[featurehub-sdk-docs](https://github.com/featurehub-io/featurehub-sdk-docs).
The files in `test/fixtures` are copies of its conformance suites, and must stay
identical to them.
