#ifndef FEATUREHUB_SRC_THREAD_UTIL_H_
#define FEATUREHUB_SRC_THREAD_UTIL_H_

#include <thread>

namespace featurehub::internal {

// Waits for a thread that has been told to stop. A listener may shut the
// provider down on that very thread, which cannot wait for itself: it is left
// to finish. Everything it uses must then be its own.
inline void JoinOrDetach(std::thread& thread) {
  if (!thread.joinable()) return;
  if (thread.get_id() == std::this_thread::get_id()) {
    thread.detach();
  } else {
    thread.join();
  }
}

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_THREAD_UTIL_H_
