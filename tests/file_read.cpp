#include "native/service/file_logical_lane.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <latch>
#include <thread>
namespace reader = pal::native_v1::execution::file_read;
namespace logical = pal::native_v1::execution::logical;
using pal::shell::service::FileLogicalLane;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "read lane %d: %s\n", __LINE__, #x);                                                                                                \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
enum class Fault { none, source, render, lines, publication, hold };
std::atomic<Fault> fault{Fault::none};
std::atomic<unsigned> hits{0};
extern "C" void* __real__Znwm(std::size_t);
extern "C" void* __wrap__Znwm(std::size_t size) {
#ifdef __GLIBCXX__
  using Node = std::_Rb_tree_node<std::pair<std::string const, logical::Snapshot>>;
  if(fault == Fault::publication && size == sizeof(Node)) {
    ++hits;
    throw std::bad_alloc();
  }
#endif
  return __real__Znwm(size);
}
extern "C" void* __real__ZnwmRKSt9nothrow_t(std::size_t, std::nothrow_t const&) noexcept;
extern "C" void* __wrap__ZnwmRKSt9nothrow_t(std::size_t size, std::nothrow_t const& tag) noexcept {
  if((fault == Fault::source && size == sizeof(reader::SourceState)) || (fault == Fault::render && size == sizeof(reader::RenderState))) {
    ++hits;
    return nullptr;
  }
  return __real__ZnwmRKSt9nothrow_t(size, tag);
}
extern "C" void* __real__ZnamRKSt9nothrow_t(std::size_t, std::nothrow_t const&) noexcept;
extern "C" void* __wrap__ZnamRKSt9nothrow_t(std::size_t size, std::nothrow_t const& tag) noexcept {
  if(fault == Fault::lines && size == 2 * sizeof(reader::Line)) {
    ++hits;
    return nullptr;
  }
  return __real__ZnamRKSt9nothrow_t(size, tag);
}
struct Held {
  uv_async_t resume{};
  uv_work_t* work = nullptr;
  uv_after_work_cb after = nullptr;
  int status = 0;
  unsigned submitted = 0;
  std::latch arrived{1};
};
std::optional<Held> held;
extern "C" int __real_uv_queue_work(uv_loop_t*, uv_work_t*, uv_work_cb, uv_after_work_cb);
extern "C" int __wrap_uv_queue_work(uv_loop_t* loop, uv_work_t* work, uv_work_cb body, uv_after_work_cb after) {
  if(fault != Fault::hold || ++held->submitted != 2) return __real_uv_queue_work(loop, work, body, after);
  held->after = after;
  CHECK(uv_async_init(loop, &held->resume, [](uv_async_t* handle) {
          held->after(held->work, held->status);
          uv_close(reinterpret_cast<uv_handle_t*>(handle), nullptr);
        }) == 0);
  return __real_uv_queue_work(loop, work, body, [](uv_work_t* request, int status) {
    held->work = request;
    held->status = status;
    held->arrived.count_down();
  });
}
int main() {
  auto pattern = (std::filesystem::temp_directory_path() / "pal-read-lane-XXXXXX").string();
  uv_fs_t directory{};
  CHECK(uv_fs_mkdtemp(nullptr, &directory, pattern.c_str(), nullptr) == 0);
  const std::filesystem::path root(directory.path);
  uv_fs_req_cleanup(&directory);
  const auto path = root / "source";
  {
    std::ofstream file(path, std::ios::binary);
    file << "a\nb\n";
    CHECK(file.good());
  }
  auto setup = [](FileLogicalLane& lane) {
    auto store = lane.logical_create();
    CHECK(store.code == logical::Code::ok);
    CHECK(lane.logical_call<logical::Receipt<logical::Context>>(store.value, [](logical::Store& value) { return value.begin({"scope", "input", 5}); }).code ==
          logical::Code::ok);
    return store.value;
  };
  auto request = [&](logical::StoreNumber store) {
    return reader::Request{store, {path.string()}, path.string(), "scope", "1", {}, {}, {{"1", "2000"}}, false, false};
  };
  {
    FileLogicalLane lane(1);
    auto store = setup(lane);
    CHECK(lane.file_registry_read_view(request(store)).code == logical::Code::invalid);
    CHECK(lane.with_registry_scope([&] {
      for(auto failure : {Fault::source, Fault::render, Fault::lines
#ifdef __GLIBCXX__
                          ,
                          Fault::publication
#endif
          }) {
        const auto before = lane.logical_read<logical::Receipt<std::uint64_t>>(
                                    store, [](logical::Store const& value) { return logical::Receipt<std::uint64_t>{logical::Code::ok, value.revision()}; })
                                .value;
        hits = 0;
        fault = failure;
        auto refused = lane.file_registry_read_view(request(store));
        fault = Fault::none;
        CHECK(hits == 1);
        if(failure == Fault::lines)
          CHECK(refused.code == logical::Code::ok && refused.value.source.failure == reader::Failure::allocation && !refused.value.spans.size);
        else CHECK(refused.code == logical::Code::allocation_failed);
        CHECK(lane.logical_read<logical::Receipt<std::uint64_t>>(
                      store, [](logical::Store const& value) { return logical::Receipt<std::uint64_t>{logical::Code::ok, value.revision()}; })
                  .value == before);
        auto recovered = lane.file_registry_read_view(request(store));
        CHECK(recovered.code == logical::Code::ok && recovered.value.source.flow.state() == reader::Flow::State::Published && recovered.value.spans.size == 2);
      }
    }) == logical::Code::ok);
    CHECK(lane.close() == logical::Code::ok);
  }
  for(unsigned scenario : {0u, 1u, 2u}) {
    const bool closing = scenario == 2;
    const bool retired = scenario == 1;
    held.emplace();
    FileLogicalLane lane(2);
    auto store = setup(lane);
    fault = Fault::hold;
    logical::Receipt<reader::Result> result{logical::Code::invalid};
    std::atomic<bool> returned{false}, joined{false};
    std::thread caller([&] {
      CHECK(lane.with_registry_scope([&] { result = lane.file_registry_read_view(request(store)); }) == logical::Code::ok);
      returned = true;
    });
    held->arrived.wait();
    CHECK(!returned && lane.file_scope_snapshot().code == logical::Code::ok);
    std::thread closer;
    if(closing) {
      closer = std::thread([&] {
        CHECK(lane.close() == logical::Code::ok);
        joined = true;
      });
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
      while(lane.logical_create().code != logical::Code::closed) {
        CHECK(std::chrono::steady_clock::now() < deadline);
        std::this_thread::yield();
      }
      CHECK(!joined && !returned);
    } else if(retired) {
      CHECK(lane.logical_retire(store).code == logical::Code::ok);
    } else {
      CHECK(lane.logical_call<logical::Status>(store,
                                               [&](logical::Store& value) {
                                                 return value.set_snapshot(
                                                     {{"scope", path.string(), "new-authority"}, 2, true, logical::SnapshotSource::mutation});
                                               })
                .code == logical::Code::ok);
    }
    CHECK(uv_async_send(&held->resume) == 0);
    caller.join();
    if(closing) {
      closer.join();
      CHECK(returned && joined && result.code == logical::Code::ok && result.value.source.flow.state() == reader::Flow::State::Published);
    } else if(retired) {
      CHECK(result.code == logical::Code::missing && result.value.spans.size == 0);
      CHECK(lane.close() == logical::Code::ok);
    } else {
      CHECK(result.code == logical::Code::stale && result.value.spans.size == 0);
      auto snapshot = lane.logical_read<logical::Receipt<std::optional<logical::Snapshot>>>(
          store, [&](logical::Store const& value) { return value.file_snapshot({"scope", path.string(), ""}); });
      CHECK(snapshot.value && snapshot.value->digest == "new-authority");
      CHECK(lane.close() == logical::Code::ok);
    }
    fault = Fault::none;
    held.reset();
  }
  std::error_code cleanup;
  std::filesystem::remove_all(root, cleanup);
  CHECK(!cleanup);
}
