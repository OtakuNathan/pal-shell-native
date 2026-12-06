#include "native/service/file_logical_lane.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>
#include <stdexcept>
using pal::shell::service::FileLogicalLane;
namespace logical = pal::shell::service::file_logical;
using Code = logical::Code;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "file logical lane %d: %s\n", __LINE__, #x);                                                                                        \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
enum class Fault { none, replies, thread, loop, executor, permit, notice, entry };
std::atomic<Fault> fault{Fault::none};
unsigned loops = 0, loop_closes = 0;
bool inside_loop = false;
thread_local bool fail_entry = false;
extern "C" void* __real__Znwm(std::size_t);
extern "C" void* __wrap__Znwm(std::size_t size) {
  if(std::exchange(fail_entry, false)) throw std::bad_alloc();
  return __real__Znwm(size);
}
extern "C" void* __real__ZnwmRKSt9nothrow_t(std::size_t, const std::nothrow_t&) noexcept;
extern "C" void* __wrap__ZnwmRKSt9nothrow_t(std::size_t size, const std::nothrow_t& tag) noexcept {
  namespace scope = pal::native_v1::execution::file_scope;
  if((fault == Fault::permit && size == sizeof(scope::Boundary::Permit)) || (fault == Fault::notice && size == sizeof(scope::Notice))) return nullptr;
  auto* value = __real__ZnwmRKSt9nothrow_t(size, tag);
  if(value && fault == Fault::entry && size == sizeof(scope::Notice)) fail_entry = true;
  return value;
}
extern "C" void* __real__ZnamRKSt9nothrow_t(std::size_t, const std::nothrow_t&) noexcept;
extern "C" void* __wrap__ZnamRKSt9nothrow_t(std::size_t size, const std::nothrow_t& tag) noexcept {
  if(fault == Fault::replies) return nullptr;
  return __real__ZnamRKSt9nothrow_t(size, tag);
}
extern "C" void* __real__ZnamSt11align_val_tRKSt9nothrow_t(std::size_t, std::align_val_t, const std::nothrow_t&) noexcept;
extern "C" void* __wrap__ZnamSt11align_val_tRKSt9nothrow_t(std::size_t size, std::align_val_t align, const std::nothrow_t& tag) noexcept {
  if(fault == Fault::replies) return nullptr;
  return __real__ZnamSt11align_val_tRKSt9nothrow_t(size, align, tag);
}
extern "C" int __real_uv_thread_create(uv_thread_t*, uv_thread_cb, void*);
extern "C" int __wrap_uv_thread_create(uv_thread_t* thread, uv_thread_cb callback, void* value) {
  return fault == Fault::thread ? UV_EAGAIN : __real_uv_thread_create(thread, callback, value);
}
extern "C" int __real_uv_loop_init(uv_loop_t*);
extern "C" int __wrap_uv_loop_init(uv_loop_t* loop) {
  if(fault == Fault::loop) return UV_ENOMEM;
  inside_loop = true;
  const int code = __real_uv_loop_init(loop);
  inside_loop = false;
  if(!code) ++loops;
  return code;
}
extern "C" int __real_uv_loop_close(uv_loop_t*);
extern "C" int __wrap_uv_loop_close(uv_loop_t* loop) {
  const int code = __real_uv_loop_close(loop);
  CHECK(code == 0);
  ++loop_closes;
  return code;
}
extern "C" int __real_uv_async_init(uv_loop_t*, uv_async_t*, uv_async_cb);
extern "C" int __wrap_uv_async_init(uv_loop_t* loop, uv_async_t* handle, uv_async_cb callback) {
  return !inside_loop && fault == Fault::executor ? UV_ENOMEM : __real_uv_async_init(loop, handle, callback);
}
int main() {
  {
    FileLogicalLane invalid(0);
    CHECK(invalid.status() == Code::invalid && invalid.init_failure().stage == FileLogicalLane::InitStage::capacity);
  }
  for(const auto fail : {Fault::replies, Fault::thread, Fault::loop, Fault::executor}) {
    fault = fail;
    FileLogicalLane refused(2);
    if(refused.status() != (fail == Fault::replies ? Code::allocation_failed : Code::unavailable))
      std::fprintf(stderr, "fault=%d status=%d stage=%d code=%d\n", int(fail), int(refused.status()), int(refused.init_failure().stage),
                   refused.init_failure().code);
    CHECK(refused.status() == (fail == Fault::replies ? Code::allocation_failed : Code::unavailable));
    const auto stage = refused.init_failure().stage;
    CHECK(stage == (fail == Fault::replies  ? FileLogicalLane::InitStage::replies
                    : fail == Fault::thread ? FileLogicalLane::InitStage::thread
                    : fail == Fault::loop   ? FileLogicalLane::InitStage::loop
                                            : FileLogicalLane::InitStage::executor));
    CHECK(refused.logical_create().code == refused.status());
    CHECK(refused.close() == Code::ok && loops == loop_closes);
  }
  fault = Fault::none;
  for(const auto failure : {Fault::permit, Fault::notice, Fault::entry}) {
    FileLogicalLane lane;
    fault = failure;
    const auto code = lane.with_registry_scope([] { CHECK(false); });
    fault = Fault::none;
    if(failure == Fault::entry) {
      CHECK(code == Code::indeterminate && lane.status() == Code::indeterminate);
    } else {
      CHECK(code == Code::allocation_failed && lane.with_registry_scope([] {}) == Code::ok);
    }
    CHECK(lane.close() == Code::ok);
  }
  {
    FileLogicalLane lane(1);
    const auto caller = std::this_thread::get_id();
    CHECK(lane.with_registry_scope([&] {
      CHECK(std::this_thread::get_id() == caller);
      CHECK(lane.logical_create().code == Code::ok); // Release has a separate capacity-one credit.
      CHECK(lane.with_registry_scope([] { CHECK(false); }) == Code::invalid);
      CHECK(lane.close() == Code::invalid);
    }) == Code::ok);
    bool raised = false;
    try {
      (void)lane.with_registry_scope([] { throw std::runtime_error("caller callback"); });
    } catch(std::runtime_error const&) { raised = true; }
    CHECK(raised && lane.with_registry_scope([] {}) == Code::ok && lane.close() == Code::ok);
  }
  {
    FileLogicalLane lane(4);
    std::latch entered{1}, resume{1};
    std::atomic<bool> joined{false};
    Code first = Code::invalid, second = Code::invalid;
    std::thread active([&] {
      first = lane.with_registry_scope([&] {
        entered.count_down();
        resume.wait();
        CHECK(lane.logical_create().code == Code::ok); // An admitted callback drains even after close.
      });
    });
    entered.wait();
    std::thread waiting([&] { second = lane.with_registry_scope([] { CHECK(false); }); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while(lane.file_scope_snapshot().value.waiting_writers != 1) {
      CHECK(std::chrono::steady_clock::now() < deadline);
      std::this_thread::yield();
    }
    std::thread closer([&] {
      CHECK(lane.close() == Code::ok);
      joined.store(true);
    });
    waiting.join();
    CHECK(second == Code::closed && !joined.load());
    resume.count_down();
    active.join();
    closer.join();
    CHECK(first == Code::ok && joined.load());
  }
  {
    FileLogicalLane lane(1);
    auto store = lane.logical_create();
    CHECK(store.code == Code::ok && store.value.value);
    auto begun = lane.logical_call<logical::Receipt<logical::Context>>(store.value, [](logical::Store& value) { return value.begin({"scope", "input", 5}); });
    CHECK(begun.code == Code::ok && begun.value.turn == 1);
    auto nested = lane.call<logical::Status>([&lane](logical::StorePool&) { return lane.logical_retire({1}); });
    CHECK(nested.code == Code::invalid); // The FF owner must never wait on itself.
    std::latch entered{1}, resume{1};
    std::atomic<bool> stopped{false};
    logical::Status receipt{Code::invalid};
    std::thread caller([&] {
      receipt = lane.call<logical::Status>([&](logical::StorePool&) {
        entered.count_down();
        resume.wait(); // Deliberately held private fixture callback.
        return logical::Status{Code::ok, true};
      });
    });
    entered.wait();
    CHECK(lane.logical_create().code == Code::full);
    std::thread closer([&] {
      CHECK(lane.close() == Code::ok);
      stopped.store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while(lane.logical_create().code != Code::closed) {
      CHECK(std::chrono::steady_clock::now() < deadline);
      std::this_thread::yield();
    }
    CHECK(!stopped.load(std::memory_order_acquire));
    resume.count_down();
    caller.join();
    closer.join();
    CHECK(receipt.code == Code::ok && receipt.value && lane.close() == Code::ok && lane.status() == Code::closed);
  }
  {
    FileLogicalLane lane;
    auto failure = lane.call<logical::Status>([](logical::StorePool& pool) -> logical::Status {
      (void)pool.create(); // An allocation/library failure may follow a partial mutation.
      throw std::bad_alloc();
    });
    CHECK(failure.code == Code::indeterminate && lane.status() == Code::indeterminate);
    CHECK(lane.logical_create().code == Code::indeterminate);
    CHECK(lane.close() == Code::ok);
  }
  {
    FileLogicalLane lane;
    auto failure =
        lane.file_registry_call<logical::Status>([](pal::shell::service::file_registry::Registry& registry, logical::StorePool& pool) -> logical::Status {
          (void)registry.sync(pool, {"scope", 0, "candidate", {}, {}, false, {}});
          throw std::bad_alloc();
        });
    CHECK(failure.code == Code::indeterminate && lane.status() == Code::indeterminate);
    CHECK(lane.logical_create().code == Code::indeterminate);
    CHECK(lane.close() == Code::ok);
  }
  CHECK(loops == loop_closes);
}
