// A private benign child is physically reaped by the test wrapper, but its
// status is unavailable to the engine. Never publish an invented exit code.
#include "runtime.h"
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <latch>
#include <sys/wait.h>

namespace {
std::atomic<bool> discard_status{false};
std::atomic<bool> interrupt_wait{false};
std::atomic<unsigned> interrupts{0};
std::atomic<unsigned> faults{0};
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
}
extern "C" pid_t __real_waitpid(pid_t, int*, int);
extern "C" pid_t __wrap_waitpid(pid_t pid, int* status, int options) {
  if(interrupt_wait.exchange(false)) {
    ++interrupts;
    errno = EINTR;
    return -1;
  }
  const auto rc = __real_waitpid(pid, status, options);
  if(rc > 0 && discard_status.exchange(false)) {
    ++faults;
    errno = ECHILD;
    return -1;
  }
  return rc;
}
int main() {
  using portal::pal_shell::Engine;
  using portal::pal_shell::Event;
  Engine engine(2);
  Event known, unknown;
  std::latch known_ready{1}, unknown_ready{1};
  engine.bind([&](const Event& event) {
    if(event.request == 1) {
      known = event;
      known_ready.count_down();
    } else if(event.request == 2) {
      unknown = event;
      unknown_ready.count_down();
    }
  });
  interrupt_wait = true;
  engine.run(1, "/bin/sh", "exit 7", "", false, 5000, 0, 4096);
  known_ready.wait();
  CHECK(interrupts == 1);
  CHECK(known.status == "exited" && known.has_returncode && known.returncode == 7 && known.signal == 0);
  discard_status = true;
  engine.run(2, "/bin/sh", "exit 0", "", false, 5000, 0, 4096);
  unknown_ready.wait();
  CHECK(faults == 1 && unknown.status == "failed" && !unknown.has_returncode && unknown.signal == 0);
  CHECK(unknown.error.starts_with("reap child"));
  engine.close();
  CHECK(engine.callback_errors() == 0);
}
