#ifndef FEATUREHUB_LOGGER_H_
#define FEATUREHUB_LOGGER_H_

#include <functional>
#include <string_view>

namespace featurehub {

enum class LogLevel { kDebug, kInfo, kWarning, kError };

// Receives the SDK's log messages. It may be called from any thread. The
// default writes warnings and errors to stderr.
using LogHandler = std::function<void(LogLevel level, std::string_view message)>;

}  // namespace featurehub

#endif  // FEATUREHUB_LOGGER_H_
