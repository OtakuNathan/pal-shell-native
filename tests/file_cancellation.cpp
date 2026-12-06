#include "native/service/file_logical_lane.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <latch>
#include <thread>
using pal::shell::service::FileLogicalLane;
namespace exec = pal::native_v1::execution;
namespace reg = exec::file_registry;
namespace logical = exec::logical;
namespace cancel = exec::file_cancellation;
thread_local bool refuse_controller = false;
extern "C" int __real_posix_memalign(void**, std::size_t, std::size_t);
extern "C" int __wrap_posix_memalign(void** memory, std::size_t alignment, std::size_t size) {
  if(refuse_controller) {
    refuse_controller = false;
    return ENOMEM;
  }
  return __real_posix_memalign(memory, alignment, size);
}
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "file cancellation %d: %s\n", __LINE__, #x);                                                                                        \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
struct Held {
  uv_async_t resume{};
  uv_work_t* work = nullptr;
  uv_after_work_cb after = nullptr;
  unsigned count = 0, target = 1;
  int status = 0;
  std::latch arrived{1};
};
std::optional<Held> held;
std::atomic<unsigned> backend_cancels = 0;
extern "C" int __real_uv_cancel(uv_req_t*);
extern "C" int __wrap_uv_cancel(uv_req_t* request) {
  ++backend_cancels;
  return __real_uv_cancel(request);
}
extern "C" int __real_uv_queue_work(uv_loop_t*, uv_work_t*, uv_work_cb, uv_after_work_cb);
extern "C" int __wrap_uv_queue_work(uv_loop_t* loop, uv_work_t* work, uv_work_cb body, uv_after_work_cb after) {
  if(!held || ++held->count != held->target) return __real_uv_queue_work(loop, work, body, after);
  held->after = after;
  CHECK(uv_async_init(loop, &held->resume, [](uv_async_t* handle) {
          held->after(held->work, held->status);
          uv_close(reinterpret_cast<uv_handle_t*>(handle), nullptr);
        }) == 0);
  return __real_uv_queue_work(loop, work, body, [](uv_work_t* work, int status) {
    held->work = work;
    held->status = status;
    held->arrived.count_down();
  });
}
auto setup(FileLogicalLane& lane) {
  return lane.file_registry_call<logical::Receipt<reg::Error>>(
      [](reg::Registry& registry, logical::StorePool& pool) { return registry.sync(pool, {"scope", 0, "initial", {}, {}, false, {}}); });
}
auto signal(FileLogicalLane& lane, std::string operation) {
  return lane.file_registry_call<logical::Status>(
      [operation = std::move(operation)](reg::Registry& registry, logical::StorePool&) { return registry.cancel({"scope", operation}); });
}
int main() {
  {
    FileLogicalLane lane(2);
    bool invoked = false;
    refuse_controller = true;
    CHECK(lane.with_registry_scope([&] { invoked = true; }) == logical::Code::allocation_failed);
    CHECK(!invoked && !refuse_controller);
    for(bool force : {false, true}) {
      CHECK(lane.with_registry_scope([&] {
        auto control = lane.file_registry_controller();
        CHECK(control);
        control->cancel(force);
        auto result = lane.file_registry_text({0, "source", {"old"}, {"new"}});
        CHECK(result.code == logical::Code::ok && result.value.cancellation == (force ? cancel::Kind::hard : cancel::Kind::soft));
        CHECK(!result.value.patch.size && !result.value.content.size);
      }) == logical::Code::ok);
    }
    CHECK(lane.close() == logical::Code::ok);
  }
  auto directory = std::filesystem::temp_directory_path() / std::filesystem::path("pal-ff-cancel-" + std::to_string(uv_hrtime()));
  CHECK(std::filesystem::create_directory(directory));
  auto path = directory / "source";
  for(unsigned mode : {0u, 1u, 2u, 3u, 4u}) {
    {
      std::ofstream file(path);
      file << "old\n";
      CHECK(file.good());
    }
    FileLogicalLane lane(4);
    CHECK(setup(lane).value == reg::Error::none);
    held.emplace();
    held->target = mode == 1 ? 2 : 1;
    backend_cancels = 0;
    std::atomic<bool> returned = false, closed = false;
    logical::StoreNumber store{};
    std::thread caller([&] {
      CHECK(lane.with_registry_scope([&] {
        auto control = lane.file_registry_controller();
        auto admission = lane.file_registry_call<logical::Receipt<reg::Admission>>(
            [control](reg::Registry& registry, logical::StorePool& pool) { return registry.begin(pool, {"scope", 0, "operation", "read", true}, control); });
        CHECK(admission.code == logical::Code::ok && admission.value.error == reg::Error::none);
        store = admission.value.store;
        if(mode == 0) {
          auto result = lane.file_registry_text({0, "source", {"old\n"}, {"new\n"}});
          CHECK(result.code == logical::Code::ok && result.value.cancellation == cancel::Kind::soft);
          CHECK(!result.value.content.size && !result.value.patch.size && !result.value.standalone.size);
        } else if(mode == 1) {
          auto result = lane.file_registry_read_view({store, {path.string()}, path.string(), "scope", "1", {}, {}, {{"1", "10"}}, false, false});
          CHECK(result.code == logical::Code::ok && result.value.source.failure == exec::file_read::Failure::cancelled);
          CHECK(!result.value.spans.size && !result.value.text.size);
        } else if(mode == 2) {
          auto result = lane.file_registry_commit({{path.string()}, {directory.string()}, 7, exec::file_commit::Bytes{"old\n"}, {"new\n"}, false});
          CHECK(result.code == logical::Code::ok && result.value.cancellation == cancel::Kind::soft);
          CHECK(result.value.applied && result.value.directory_synced && result.value.work_started);
          CHECK(result.value.stage == exec::file_commit::Stage::none && result.value.uv_error == 0);
        } else {
          auto result = lane.file_registry_io({{mode == 4 ? (directory / "made").string() : path.string()}, mode == 4 ? 2u : 0u});
          CHECK(result.code == logical::Code::ok && result.value.cancellation == cancel::Kind::soft);
          CHECK(result.value.work_started && !result.value.data.size);
        }
        auto finished = lane.file_registry_call<logical::Receipt<reg::Error>>(
            [ticket = admission.value.ticket](reg::Registry& registry, logical::StorePool&) { return registry.finish({"scope", ticket, {}}); });
        CHECK(finished.code == logical::Code::ok && finished.value == reg::Error::none);
      }) == logical::Code::ok);
      returned = true;
    });
    held->arrived.wait();
    CHECK(!returned);
    CHECK(!signal(lane, "wrong").value);
    CHECK(signal(lane, "operation").value);
    CHECK(!signal(lane, "operation").value && backend_cancels == 1 && !returned);
    if(mode == 2) {
      std::ifstream file(path);
      std::string text;
      std::getline(file, text);
      CHECK(text == "new");
    }
    if(mode == 4) CHECK(std::filesystem::is_directory(directory / "made"));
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
    CHECK(closed && returned);
    held.reset();
  }
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  CHECK(!error);
}
