#include "runtime.h"
#include <uv.h>
#include <atomic>
#include <cstdlib>
#include <latch>
#include <string>
using namespace portal::pal_shell;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
static std::atomic<int> calls{0};
static std::atomic<int> fail_at{0};
static std::atomic<int> faults{0};
static std::atomic<int> init_calls{0};
static std::atomic<int> fail_init_at{0};
extern "C" int __real_uv_poll_init(uv_loop_t*, uv_poll_t*, int);
extern "C" int __wrap_uv_poll_init(uv_loop_t* loop, uv_poll_t* handle, int fd) {
  if(++init_calls == fail_init_at.load()) { ++faults; return UV_EIO; }
  return __real_uv_poll_init(loop, handle, fd);
}
extern "C" int __real_uv_poll_start(uv_poll_t*, int, uv_poll_cb);
extern "C" int __wrap_uv_poll_start(uv_poll_t* handle, int events, uv_poll_cb cb) {
  if(++calls == fail_at.load()) { ++faults; return UV_EIO; }
  return __real_uv_poll_start(handle, events, cb);
}
int main() {
  // First registration exercises startup rollback; third registration occurs
  // inside a live stdout callback, after the two pipe watchers are installed.
  for(int failure : {-2, -1, 1, 2, 3}) {
    calls = 0; fail_at = failure; faults = 0;
    init_calls = 0; fail_init_at = failure < 0 ? -failure : 0;
    Engine engine(2);
    Event result;
    std::latch done{1};
    engine.bind([&](const Event& event) {
      if(event.request == 1) { result = event; done.count_down(); }
    });
    engine.run_limited(1, "/bin/sh", "printf ready; sleep 5", "", false, 10000, 0, 4096, 65536);
    done.wait();
    CHECK(faults == 1);
    CHECK(result.error == uv_strerror(UV_EIO));
    CHECK(result.status != "running" && result.status != "background");
    engine.close();
    CHECK(engine.callback_errors() == 0);
  }
}
