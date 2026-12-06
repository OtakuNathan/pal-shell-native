// Linux-only linker seam: exercise real engine construction and cleanup
// without starting a process, changing authority, or adding production hooks.
#include "runtime.h"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <string_view>
#include <uv.h>

namespace {
enum class Fault { none, loop_init, executor_init, blueprint_allocation };
Fault fault = Fault::none;
thread_local bool inside_loop_init = false;
thread_local bool fail_next_allocation = false;
std::atomic<unsigned> initialized{}, closed{}, executor_initialized{}, allocation_faults{};

#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "engine startup line %d: %s\n", __LINE__, #x);                                                                                      \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
}
extern "C" int __real_uv_loop_init(uv_loop_t*);
extern "C" int __real_uv_loop_close(uv_loop_t*);
extern "C" int __real_uv_async_init(uv_loop_t*, uv_async_t*, uv_async_cb);
extern "C" int __real_posix_memalign(void**, size_t, size_t);

extern "C" int __wrap_uv_loop_init(uv_loop_t* loop) {
  if(fault == Fault::loop_init) return UV_ENOMEM;
  inside_loop_init = true;
  int rc = __real_uv_loop_init(loop);
  inside_loop_init = false;
  if(!rc) ++initialized;
  return rc;
}

extern "C" int __wrap_uv_loop_close(uv_loop_t* loop) {
  int rc = __real_uv_loop_close(loop);
  CHECK(rc == 0);
  ++closed;
  return rc;
}

extern "C" int __wrap_uv_async_init(uv_loop_t* loop, uv_async_t* handle, uv_async_cb callback) {
  if(inside_loop_init) return __real_uv_async_init(loop, handle, callback);
  if(fault == Fault::executor_init) return UV_ENOMEM;
  int rc = __real_uv_async_init(loop, handle, callback);
  if(!rc) {
    ++executor_initialized;
    if(fault == Fault::blueprint_allocation) fail_next_allocation = true;
  }
  return rc;
}

extern "C" int __wrap_posix_memalign(void** value, size_t align, size_t size) {
  // Historically the heap-owned blueprint allocated here. Keep the trap
  // armed to prove inline blueprint startup does not need this allocation.
  if(fail_next_allocation) {
    fail_next_allocation = false;
    ++allocation_faults;
    return ENOMEM;
  }
  return __real_posix_memalign(value, align, size);
}

int main() {
  using portal::pal_shell::Engine;
  fault = Fault::loop_init;
  try {
    Engine engine(1);
    CHECK(false);
  } catch(const std::runtime_error& failure) { CHECK(std::string_view(failure.what()) == "uv_loop_init failed"); }
  CHECK(initialized == 0 && closed == 0 && executor_initialized == 0);

  fault = Fault::executor_init;
  try {
    Engine engine(1);
    CHECK(false);
  } catch(const std::runtime_error& failure) { CHECK(std::string_view(failure.what()) == uv_strerror(UV_ENOMEM)); }
  CHECK(initialized == 1 && closed == 1 && executor_initialized == 0);

  fault = Fault::blueprint_allocation;
  {
    Engine engine(1);
    engine.close();
  }
  CHECK(initialized == 2 && closed == 2 && executor_initialized == 1 && allocation_faults == 0);

  fault = Fault::loop_init;
  auto loop_failure = std::get<portal::pal_shell::EngineInitFailure>(Engine::create(1));
  CHECK(loop_failure.stage == portal::pal_shell::EngineInitStage::loop && loop_failure.code == UV_ENOMEM);
  fault = Fault::executor_init;
  auto executor_failure = std::get<portal::pal_shell::EngineInitFailure>(Engine::create(1));
  CHECK(executor_failure.stage == portal::pal_shell::EngineInitStage::executor && executor_failure.code == UV_ENOMEM);
  CHECK(initialized == 3 && closed == 3);
  fault = Fault::none;
  for(unsigned i = 0; i < 32; ++i) {
    Engine engine(1);
    engine.close();
    engine.close();
  }
  CHECK(initialized == 35 && closed == 35 && executor_initialized == 33);
}
