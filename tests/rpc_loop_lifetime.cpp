#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <flow/flow.h>
#include <extension/external_async_awaitable.h>
#include <uv.h>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <new>
#include <thread>
#include <vector>
#include "rpc_transport.h"
#define CHECK(x) do { if(!(x)) { std::fprintf(stderr, "check failed at line %d: %s\n", __LINE__, #x); std::abort(); } } while(false)
using Loop = shell_transport::Loop;
enum class Fault { none, object, thread, loop, executor, allocation, timer, probe };
static std::atomic<Fault> fault{Fault::none};
static std::atomic<unsigned> starts{0}, joins{0}, loops{0}, closes{0}, probes{0};
static std::atomic<bool> fail_allocation{false};
static thread_local bool inside_loop = false;
extern "C" void* __real__Znwm(std::size_t);
extern "C" void* __wrap__Znwm(std::size_t size) {
  if(fail_allocation.exchange(false)) throw std::bad_alloc();
  return __real__Znwm(size);
}
extern "C" void* __real__ZnwmRKSt9nothrow_t(std::size_t, const std::nothrow_t&);
extern "C" void* __wrap__ZnwmRKSt9nothrow_t(std::size_t size, const std::nothrow_t& tag) {
  if(fault == Fault::object) return nullptr;
  return __real__ZnwmRKSt9nothrow_t(size, tag);
}
extern "C" int __real_uv_thread_create(uv_thread_t*, uv_thread_cb, void*);
extern "C" int __wrap_uv_thread_create(uv_thread_t* thread, uv_thread_cb entry, void* data) {
  if(fault == Fault::thread) return UV_EAGAIN;
  const auto code = __real_uv_thread_create(thread, entry, data);
  if(!code) ++starts;
  return code;
}
extern "C" int __real_uv_thread_join(uv_thread_t*);
extern "C" int __wrap_uv_thread_join(uv_thread_t* thread) {
  const auto code = __real_uv_thread_join(thread);
  if(!code) ++joins;
  return code;
}
extern "C" int __real_uv_loop_init(uv_loop_t*);
extern "C" int __wrap_uv_loop_init(uv_loop_t* loop) {
  if(fault == Fault::loop) return UV_ENOMEM;
  inside_loop = true;
  const auto code = __real_uv_loop_init(loop);
  inside_loop = false;
  if(!code) { ++loops; if(fault == Fault::allocation) fail_allocation = true; }
  return code;
}
extern "C" int __real_uv_loop_close(uv_loop_t*);
extern "C" int __wrap_uv_loop_close(uv_loop_t* loop) {
  const auto code = __real_uv_loop_close(loop);
  CHECK(!code); ++closes;
  return code;
}
extern "C" int __real_uv_async_init(uv_loop_t*, uv_async_t*, uv_async_cb);
extern "C" int __wrap_uv_async_init(uv_loop_t* loop, uv_async_t* handle, uv_async_cb callback) {
  if(!inside_loop && fault == Fault::executor) return UV_ENOMEM;
  return __real_uv_async_init(loop, handle, callback);
}
extern "C" int __real_uv_timer_init(uv_loop_t*, uv_timer_t*);
extern "C" int __wrap_uv_timer_init(uv_loop_t* loop, uv_timer_t* timer) {
  if(fault == Fault::timer) return UV_ENOMEM;
  return __real_uv_timer_init(loop, timer);
}
extern "C" int __real_uv_timer_start(uv_timer_t*, uv_timer_cb, uint64_t, uint64_t);
extern "C" int __wrap_uv_timer_start(uv_timer_t* timer, uv_timer_cb callback, uint64_t delay, uint64_t repeat) {
  if(fault == Fault::probe) { ++probes; return UV_ENOMEM; }
  return __real_uv_timer_start(timer, callback, delay, repeat);
}
int main() {
  const std::array faults{Fault::object, Fault::thread, Fault::loop, Fault::executor, Fault::allocation, Fault::timer};
  const std::array stages{Loop::InitStage::allocation, Loop::InitStage::thread, Loop::InitStage::loop,
                          Loop::InitStage::executor, Loop::InitStage::allocation, Loop::InitStage::shutdown_timer};
  for(unsigned i = 0; i < faults.size(); ++i) {
    fault = faults[i];
    auto result = Loop::create();
    CHECK(std::holds_alternative<Loop::InitFailure>(result));
    CHECK(std::get<Loop::InitFailure>(result).stage == stages[i]);
    CHECK(starts == joins && loops == closes);
  }
  fault = Fault::none;
  {
    auto result = Loop::create();
    auto owner = std::move(std::get<std::unique_ptr<Loop>>(result));
    std::latch entered{1}, release{1};
    std::atomic<unsigned> ran{0};
    owner->post([&] { entered.count_down(); release.wait(); });
    entered.wait();
    for(unsigned i = 0; i < 256; ++i)
      CHECK(owner->try_post([&] { ++ran; }) == Loop::PostResult::accepted);
    CHECK(owner->try_post([] {}) == Loop::PostResult::capacity);
    CHECK(owner->queued == 256);
    std::thread first([&] { CHECK(owner->close()); });
    while(!owner->admission.closing()) std::this_thread::yield();
    std::thread second([&] { CHECK(owner->close()); });
    CHECK(owner->try_post([] {}) == Loop::PostResult::closed);
    release.count_down(); first.join(); second.join();
    CHECK(ran == 256 && owner->queued == 0 && owner->admission.drained());
    CHECK(owner->close());
    // OS thread identifiers may be reused after join; they grant no owner
    // affinity once the callback lane has exited.
    owner->loop_thread = uv_thread_self();
    CHECK(!owner->on_owner_thread() && owner->close());
  }
  CHECK(starts == joins && loops == closes);
  for(auto failure : {Fault::none, Fault::probe}) {
    fault = failure;
    Loop owner;
    // A publisher paused after admission but before publication prevents join.
    CHECK(owner.admission.try_acquire());
    std::atomic<bool> done{false};
    std::thread closer([&] { CHECK(owner.close()); done = true; });
    while(!owner.admission.closing()) std::this_thread::yield();
    if(failure == Fault::probe) while(!probes.load()) std::this_thread::yield();
    CHECK(!done);
    owner.admission.release();
    closer.join(); CHECK(done && owner.admission.drained());
  }
  fault = Fault::none;
  {
    Loop owner;
    std::latch checked{1};
    owner.post([&] { CHECK(!owner.close()); checked.count_down(); });
    checked.wait();
    CHECK(!owner.admission.closing());
    owner.post([] { throw std::bad_alloc(); }); // executor catches task exceptions
    CHECK(owner.close());
    CHECK(owner.queued == 0 && owner.admission.drained());
  }
  CHECK(starts == joins && loops == closes);
  std::printf("6 startup faults, 256 queued tasks, concurrent close, delayed admission, timer fallback and owner-thread rejection passed\n");
}
