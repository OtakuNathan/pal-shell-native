#include "native/service/file_logical_lane.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>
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
enum class Fault { none, replies, thread, loop, executor };
Fault fault = Fault::none;
unsigned loops = 0, loop_closes = 0;
bool inside_loop = false;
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
