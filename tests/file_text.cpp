#include "native/service/file_logical_lane.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>
namespace text = pal::native_v1::execution::file_text;
namespace logical = pal::native_v1::execution::logical;
using pal::shell::service::FileLogicalLane;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "text lane %d: %s\n", __LINE__, #x);                                                                                                \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
enum class Fault { none, state, array, reject, cancel, hold };
std::atomic<Fault> fault{Fault::none};
std::atomic<unsigned> position{0}, seen{0};
extern "C" void* __real__ZnwmRKSt9nothrow_t(std::size_t, std::nothrow_t const&) noexcept;
extern "C" void* __wrap__ZnwmRKSt9nothrow_t(std::size_t size, std::nothrow_t const& tag) noexcept {
  if(fault == Fault::state && size == sizeof(text::State)) {
    ++seen;
    return nullptr;
  }
  return __real__ZnwmRKSt9nothrow_t(size, tag);
}
extern "C" void* __real__ZnamRKSt9nothrow_t(std::size_t, std::nothrow_t const&) noexcept;
extern "C" void* __wrap__ZnamRKSt9nothrow_t(std::size_t size, std::nothrow_t const& tag) noexcept {
  if(fault == Fault::array && ++seen == position) return nullptr;
  return __real__ZnamRKSt9nothrow_t(size, tag);
}
struct Held {
  uv_async_t resume{};
  uv_work_t* work = nullptr;
  uv_after_work_cb after = nullptr;
  int status = 0;
  std::latch arrived{1};
};
std::optional<Held> held;
extern "C" int __real_uv_queue_work(uv_loop_t*, uv_work_t*, uv_work_cb, uv_after_work_cb);
extern "C" int __wrap_uv_queue_work(uv_loop_t* loop, uv_work_t* work, uv_work_cb body, uv_after_work_cb after) {
  if(fault == Fault::reject) return UV_EBUSY;
  if(fault == Fault::cancel) {
    held->after = after;
    return __real_uv_queue_work(loop, work, [](uv_work_t*) {}, [](uv_work_t* w, int) { held->after(w, UV_ECANCELED); });
  }
  if(fault != Fault::hold) return __real_uv_queue_work(loop, work, body, after);
  held->after = after;
  CHECK(uv_async_init(loop, &held->resume, [](uv_async_t* handle) {
          held->after(held->work, held->status);
          uv_close(reinterpret_cast<uv_handle_t*>(handle), nullptr);
        }) == 0);
  return __real_uv_queue_work(loop, work, body, [](uv_work_t* w, int status) {
    held->work = w;
    held->status = status;
    held->arrived.count_down();
  });
}
text::Request request() {
  return {1, "source", {"one\ntwo\nthree\n"}, {}, true, {}, {{{"two"}, {"中😀\nnew"}, false, true}, {{"missing"}, {"x"}, false, true}}};
}
void good(logical::Receipt<text::Result> const& value) {
  CHECK(value.code == logical::Code::ok && value.value.stage == pal::native_v1::execution::file_io::Stage::none);
  CHECK(text::view(value.value.content) == "one\n中😀\nnew\nthree\n" && value.value.patch.size && value.value.match_count == 1);
  CHECK(value.value.applied.size == 1 && value.value.applied[0] == 0 && value.value.failures[1].error == text::Error::not_found);
}
void empty(text::Result const& value) {
  CHECK(!value.content.size && !value.patch.size && !value.match_count && !value.applied.size && !value.standalone.size && !value.inherited.size &&
        !value.failures.size);
}
int main() {
  {
    FileLogicalLane lane(1);
    CHECK(lane.file_registry_text(request()).code == logical::Code::invalid);
    CHECK(lane.with_registry_scope([&] {
      fault = Fault::state;
      seen = 0;
      auto refused = lane.file_registry_text(request());
      fault = Fault::none;
      CHECK(seen == 1 && refused.code == logical::Code::allocation_failed);
      empty(refused.value);
      good(lane.file_registry_text(request()));
      unsigned refused_arrays = 0;
      for(unsigned i = 1; i < 100; ++i) {
        position = i;
        seen = 0;
        fault = Fault::array;
        auto result = lane.file_registry_text(request());
        fault = Fault::none;
        if(seen < i) {
          good(result);
          break;
        }
        ++refused_arrays;
        CHECK(result.code == logical::Code::ok && result.value.stage == pal::native_v1::execution::file_io::Stage::allocation);
        empty(result.value);
        good(lane.file_registry_text(request()));
      }
      CHECK(refused_arrays > 15 && refused_arrays < 99);
      std::printf("text planner: %u allocation refusal points recovered\n", refused_arrays);
      for(auto failure : {Fault::reject, Fault::cancel}) {
        held.emplace();
        fault = failure;
        auto result = lane.file_registry_text(request());
        fault = Fault::none;
        held.reset();
        CHECK(result.code == logical::Code::ok && result.value.error);
        empty(result.value);
        good(lane.file_registry_text(request()));
      }
    }) == logical::Code::ok);
    CHECK(lane.close() == logical::Code::ok);
  }
  {
    FileLogicalLane lane(3);
    held.emplace();
    fault = Fault::hold;
    std::atomic<bool> returned = false, closed = false;
    std::thread caller([&] {
      CHECK(lane.with_registry_scope([&] { good(lane.file_registry_text(request())); }) == logical::Code::ok);
      returned = true;
    });
    held->arrived.wait();
    CHECK(!returned);
    CHECK(lane.logical_create().code == logical::Code::ok);
    std::thread closer([&] {
      CHECK(lane.close() == logical::Code::ok);
      closed = true;
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while(lane.logical_create().code != logical::Code::closed) {
      CHECK(std::chrono::steady_clock::now() < deadline);
      std::this_thread::yield();
    }
    CHECK(!closed && !returned);
    CHECK(uv_async_send(&held->resume) == 0);
    caller.join();
    closer.join();
    fault = Fault::none;
    held.reset();
    CHECK(returned && closed);
  }
}
