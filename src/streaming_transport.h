#ifndef FEATUREHUB_SRC_STREAMING_TRANSPORT_H_
#define FEATUREHUB_SRC_STREAMING_TRANSPORT_H_

#include <memory>

#include "featurehub/transport.h"
#include "src/thread_util.h"

namespace featurehub::internal {

// Follows FeatureHub Edge's stream of server-sent events, reconnecting when it
// ends.
class StreamingTransport : public Transport {
 public:
  explicit StreamingTransport(TransportTarget target);
  ~StreamingTransport() override;

  void Start() override;
  void ContextChanged() override;
  void Close() override;

 private:
  class Worker;
  std::shared_ptr<Worker> worker_;
  WorkerThread thread_;
};

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_STREAMING_TRANSPORT_H_
