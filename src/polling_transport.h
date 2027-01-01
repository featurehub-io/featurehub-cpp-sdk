#ifndef FEATUREHUB_SRC_POLLING_TRANSPORT_H_
#define FEATUREHUB_SRC_POLLING_TRANSPORT_H_

#include <memory>

#include "featurehub/transport.h"
#include "src/thread_util.h"

namespace featurehub::internal {

// Polls FeatureHub Edge, on a timer or as flags are resolved.
class PollingTransport : public Transport {
 public:
  explicit PollingTransport(TransportTarget target);
  ~PollingTransport() override;

  void Start() override;
  void ContextChanged() override;
  void RefreshIfStale(std::chrono::milliseconds max_wait) override;
  void Close() override;

 private:
  class Worker;
  std::shared_ptr<Worker> worker_;
  WorkerThread thread_;
};

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_POLLING_TRANSPORT_H_
