#include "runtime.h"
#include <uv.h>
#include <atomic>
#include <cstdlib>
#include <latch>
#include <semaphore>
using namespace portal::pal_shell;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
static std::atomic<int> init_calls{0}, start_calls{0}, fail_init{0}, fail_start{0}, faults{0};
extern "C" int __real_uv_timer_init(uv_loop_t*, uv_timer_t*);
extern "C" int __wrap_uv_timer_init(uv_loop_t* loop, uv_timer_t* timer) {
  if(++init_calls == fail_init) { ++faults; return UV_ENOMEM; }
  return __real_uv_timer_init(loop, timer);
}
extern "C" int __real_uv_timer_start(uv_timer_t*, uv_timer_cb, uint64_t, uint64_t);
extern "C" int __wrap_uv_timer_start(uv_timer_t* timer, uv_timer_cb cb, uint64_t timeout, uint64_t repeat) {
  if(++start_calls == fail_start) { ++faults; return UV_EINVAL; }
  return __real_uv_timer_start(timer, cb, timeout, repeat);
}
int main() {
  for(int mode : {-2, -1, 1, 2}) {
    init_calls = 0; start_calls = 0; faults = 0;
    fail_init = mode < 0 ? -mode : 0; fail_start = mode > 0 ? mode : 0;
    Engine engine(2);
    Event result;
    std::latch done{1};
    engine.bind([&](const Event& event) {
      if(event.request == 1) { result = event; done.count_down(); }
    });
    engine.run(1, "/bin/sh", "sleep 5", "", false, 5000, 10000, 4096);
    done.wait();
    CHECK(faults == 1 && result.status == "failed");
    CHECK(result.error == uv_strerror(mode < 0 ? UV_ENOMEM : UV_EINVAL));
    engine.close();
    CHECK(engine.callback_errors() == 0);
  }
  // Each fault is armed after the initial background snapshot, so it reaches
  // the requested live control rather than either startup timer.
  for(bool fail_initialization : {false, true}) {
    for(int control = 0; control < 5; ++control) {
      init_calls = 0; start_calls = 0; faults = 0; fail_init = 0; fail_start = 0;
      Engine engine(2);
      Event reply, terminal;
      std::binary_semaphore replied{0};
      std::latch finished{1};
      engine.bind([&](const Event& event) {
        if(event.request) { reply = event; replied.release(); }
        else if(event.event_kind == "terminal") { terminal = event; finished.count_down(); }
      });
      engine.run(1, "/bin/sh", "sleep 20", "", false, 0, 30000, 4096);
      replied.acquire();
      CHECK(reply.session != 0);
      const auto session = reply.session;
      if(fail_initialization) fail_init = init_calls.load() + 1;
      else fail_start = start_calls.load() + 1;
      switch(control) {
      case 0: engine.read(2, session, 10000); break;
      case 1: engine.watch(2, session, 10000, 0); break;
      case 2: engine.extend(2, session, 1000); break;
      case 3: engine.watch(2, session, 10000, 1000); break;
      case 4: engine.terminate(2, session); break;
      }
      replied.acquire();
      CHECK(faults == 1);
      if(control != 4) {
        CHECK(reply.status == "rejected");
        CHECK(reply.error == uv_strerror(fail_initialization ? UV_ENOMEM : UV_EINVAL));
      }
      if(control < 2) {
        engine.read(3, session, 0);
        replied.acquire();
        CHECK(!reply.has_returncode);
        if(control == 1) CHECK(!reply.watching);
        // Failed read/watch must leave the session usable; a later watch works.
        engine.watch(4, session, 10000, 0);
        replied.acquire();
        CHECK(reply.watching && reply.status != "rejected");
        engine.terminate(5, session);
        replied.acquire();
      }
      finished.wait();
      CHECK(terminal.status == "cancelled" && terminal.has_returncode);
      engine.close();
      CHECK(engine.callback_errors() == 0);
    }
  }

}
