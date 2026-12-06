#include "runtime.h"
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <latch>
#include <cstdio>
using namespace portal::pal_shell;
#define CHECK(x) do { if(!(x)) { std::fprintf(stderr, "failed %d: %s\n", __LINE__, #x); std::abort(); } } while(false)
static std::atomic<bool> reject{false};
extern "C" int __real_posix_memalign(void**, size_t, size_t);
extern "C" int __wrap_posix_memalign(void** memory, size_t align, size_t size) {
  if(reject.exchange(false)) return ENOMEM;
  return __real_posix_memalign(memory, align, size);
}
int main() {
  Engine engine(2);
  Event failed, next;
  std::latch first{1}, second{1};
  engine.bind([&](const Event& event) {
    if(event.request == 1) { failed = event; first.count_down(); }
    if(event.request == 2) { next = event; second.count_down(); }
  });
  reject = true;
  engine.run(1, "/bin/sh", "exit 0", "", false, 5000, 0, 4096);
  first.wait();
  // The old separately allocated controller threw here. The controller now
  // lives inside the registry Session, so this request needs no aligned alloc.
  CHECK(failed.status == "exited" && failed.has_returncode && failed.returncode == 0);
  CHECK(reject.exchange(false));
  engine.run(2, "/bin/sh", "exit 7", "", false, 5000, 0, 4096);
  second.wait();
  CHECK(next.status == "exited" && next.has_returncode && next.returncode == 7);
  engine.close();
}
