#include "runtime.h"
#include <uv.h>
#include <atomic>
#include <cstdlib>
#include <cerrno>
#include <latch>
#include <stdexcept>
#include <sys/wait.h>
using namespace portal::pal_shell;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
static std::atomic<bool> reject{false};
static std::atomic<int> failures{0};
extern "C" int __real_uv_thread_create(uv_thread_t*, uv_thread_cb, void*);
extern "C" int __wrap_uv_thread_create(uv_thread_t* thread, uv_thread_cb entry, void* argument) {
  if(reject.exchange(false)) { ++failures; return UV_EAGAIN; }
  return __real_uv_thread_create(thread, entry, argument);
}
int main() {
  reject = true;
  try { Engine engine(1); std::abort(); }
  catch(const std::runtime_error& error) { CHECK(std::string(error.what()) == uv_strerror(UV_EAGAIN)); }
  CHECK(failures == 1);
  reject = true;
  auto failure = std::get<EngineInitFailure>(Engine::create(1));
  CHECK(failure.stage == EngineInitStage::thread && failure.code == UV_EAGAIN);
  CHECK(failures == 2);
  {
    Engine engine(2);
    Event received;
    std::latch done{1};
    engine.bind([&](const Event& event) {
      if(event.request == 1) { received = event; done.count_down(); }
    });
    reject = true;
    engine.run(1, "/bin/sh", "sleep 20", "", false, 5000, 10000, 4096);
    done.wait();
    CHECK(failures == 3 && received.status == "failed");
    CHECK(received.error == uv_strerror(UV_EAGAIN));
    engine.close();
    CHECK(engine.callback_errors() == 0);
  }
  int status = 0;
  CHECK(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD);
}
