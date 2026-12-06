#include "native/service/file_logical_lane.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <latch>
#include <thread>
namespace io = pal::native_v1::execution::file_io;
using pal::shell::service::FileLogicalLane;
using Code = pal::native_v1::execution::logical::Code;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "file io lane %d: %s\n", __LINE__, #x);                                                                                             \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
enum class Fault { none, state, buffer, grow, submission, metadata, read, close, cancelled, hold };
std::atomic<Fault> fault{Fault::none};
std::atomic<unsigned> allocation_faults{0}, reads{0}, closes{0};
extern "C" void* __real__ZnwmRKSt9nothrow_t(std::size_t, const std::nothrow_t&) noexcept;
extern "C" void* __wrap__ZnwmRKSt9nothrow_t(std::size_t size, const std::nothrow_t& tag) noexcept {
  if(fault == Fault::state && size == sizeof(io::State)) {
    ++allocation_faults;
    return nullptr;
  }
  return __real__ZnwmRKSt9nothrow_t(size, tag);
}
extern "C" void* __real__ZnamRKSt9nothrow_t(std::size_t, const std::nothrow_t&) noexcept;
extern "C" void* __wrap__ZnamRKSt9nothrow_t(std::size_t size, const std::nothrow_t& tag) noexcept {
  if((fault == Fault::buffer && size == 65536) || (fault == Fault::grow && size == 131072)) {
    ++allocation_faults;
    return nullptr;
  }
  return __real__ZnamRKSt9nothrow_t(size, tag);
}
struct Held {
  uv_async_t resume{};
  uv_work_t* work = nullptr;
  uv_after_work_cb after = nullptr;
  int status = 0;
  std::latch arrived{1};
} held;
uv_after_work_cb cancelled_after = nullptr;
extern "C" int __real_uv_queue_work(uv_loop_t*, uv_work_t*, uv_work_cb, uv_after_work_cb);
extern "C" int __wrap_uv_queue_work(uv_loop_t* loop, uv_work_t* work, uv_work_cb body, uv_after_work_cb after) {
  if(fault == Fault::submission) return UV_EAGAIN;
  if(fault == Fault::cancelled) {
    // Inject libuv's cancelled-before-work callback contract. The real pool
    // runs an empty body, so the business phase remains Queued until callback.
    cancelled_after = after;
    return __real_uv_queue_work(loop, work, [](uv_work_t*) {}, [](uv_work_t* request, int) { cancelled_after(request, UV_ECANCELED); });
  }
  if(fault == Fault::hold) {
    held.after = after;
    CHECK(uv_async_init(loop, &held.resume, [](uv_async_t* handle) {
            held.after(held.work, held.status);
            uv_close(reinterpret_cast<uv_handle_t*>(handle), nullptr);
          }) == 0);
    return __real_uv_queue_work(loop, work, body, [](uv_work_t* request, int status) {
      held.work = request;
      held.status = status;
      held.arrived.count_down();
    });
  }
  return __real_uv_queue_work(loop, work, body, after);
}
extern "C" int __real_uv_fs_fstat(uv_loop_t*, uv_fs_t*, uv_file, uv_fs_cb);
extern "C" int __wrap_uv_fs_fstat(uv_loop_t* loop, uv_fs_t* request, uv_file fd, uv_fs_cb callback) {
  return fault == Fault::metadata ? UV_EIO : __real_uv_fs_fstat(loop, request, fd, callback);
}
extern "C" int __real_uv_fs_read(uv_loop_t*, uv_fs_t*, uv_file, const uv_buf_t[], unsigned, int64_t, uv_fs_cb);
extern "C" int __wrap_uv_fs_read(uv_loop_t* loop, uv_fs_t* request, uv_file fd, const uv_buf_t buffers[], unsigned count, int64_t offset, uv_fs_cb callback) {
  if(fault == Fault::read && reads++ == 1) return UV_EIO;
  return __real_uv_fs_read(loop, request, fd, buffers, count, offset, callback);
}
extern "C" int __real_uv_fs_close(uv_loop_t*, uv_fs_t*, uv_file, uv_fs_cb);
extern "C" int __wrap_uv_fs_close(uv_loop_t* loop, uv_fs_t* request, uv_file fd, uv_fs_cb callback) {
  ++closes;
  const auto code = __real_uv_fs_close(loop, request, fd, callback);
  return fault == Fault::close && code == 0 ? UV_EIO : code;
}
int main() {
  auto pattern = (std::filesystem::temp_directory_path() / "pal-io-lane-XXXXXX").string();
  uv_fs_t directory{};
  CHECK(uv_fs_mkdtemp(nullptr, &directory, pattern.c_str(), nullptr) == 0);
  const std::filesystem::path root(directory.path);
  uv_fs_req_cleanup(&directory);
  const auto path = root / "file";
  const std::string content(200000, 'x');
  {
    std::ofstream output(path, std::ios::binary);
    output << content;
    CHECK(output.good());
  }
  auto request = [&] { return io::Request{{path.string()}, 0}; };
  {
    FileLogicalLane lane(1);
    CHECK(lane.file_registry_io(request()).code == Code::invalid);
    CHECK(lane.with_registry_scope([&] {
      for(auto fail : {Fault::state, Fault::buffer, Fault::grow, Fault::submission, Fault::metadata, Fault::read, Fault::close, Fault::cancelled}) {
        fault = fail;
        allocation_faults = reads = closes = 0;
        auto receipt = lane.file_registry_io(request());
        fault = Fault::none;
        if(fail == Fault::state) CHECK(receipt.code == Code::allocation_failed && allocation_faults == 1 && closes == 0);
        else {
          CHECK(receipt.code == Code::ok && receipt.value.data.size == 0 && !receipt.value.data.bytes);
          auto const stage = receipt.value.stage;
          if(fail == Fault::buffer || fail == Fault::grow) CHECK(stage == io::Stage::allocation && allocation_faults == 1 && closes == 1);
          if(fail == Fault::submission) CHECK(stage == io::Stage::submission && closes == 0);
          if(fail == Fault::metadata) CHECK(stage == io::Stage::metadata && closes == 1);
          if(fail == Fault::read) CHECK(stage == io::Stage::read && reads == 2 && closes == 1);
          if(fail == Fault::close) CHECK(stage == io::Stage::close && closes == 1);
          if(fail == Fault::cancelled) CHECK(stage == io::Stage::backend && closes == 0);
        }
        auto recovered = lane.file_registry_io(request());
        CHECK(recovered.code == Code::ok && recovered.value.stage == io::Stage::none && recovered.value.data.size == content.size());
      }
    }) == Code::ok);
    CHECK(lane.close() == Code::ok);
  }
  {
    FileLogicalLane lane(2);
    fault = Fault::hold;
    std::atomic<bool> returned{false}, joined{false};
    std::thread caller([&] {
      CHECK(lane.with_registry_scope([&] {
        auto receipt = lane.file_registry_io(request());
        CHECK(receipt.code == Code::ok && receipt.value.stage == io::Stage::none);
        CHECK(std::string_view(receipt.value.data.bytes.get(), receipt.value.data.size) == content);
      }) == Code::ok);
      returned = true;
    });
    held.arrived.wait();
    CHECK(!returned && lane.file_scope_snapshot().code == Code::ok);
    std::latch closing{1};
    std::thread closer([&] {
      closing.count_down();
      CHECK(lane.close() == Code::ok);
      joined = true;
    });
    closing.wait();
    CHECK(!joined && !returned);
    CHECK(uv_async_send(&held.resume) == 0);
    caller.join();
    closer.join();
    CHECK(returned && joined);
    fault = Fault::none;
  }
  std::error_code cleanup;
  std::filesystem::remove_all(root, cleanup);
  CHECK(!cleanup);
}
