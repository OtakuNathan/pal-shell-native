#include "native/service/file_logical_lane.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <latch>
#include <thread>
#include <sys/stat.h>
namespace cas = pal::native_v1::execution::file_commit;
using pal::shell::service::FileLogicalLane;
using Code = pal::native_v1::execution::logical::Code;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "file commit lane %d: %s\n", __LINE__, #x);                                                                                         \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
enum class Fault { none, allocation, submission, write, sync, close, hold };
std::atomic<Fault> fault{Fault::none};
std::atomic<unsigned> allocation_faults{0};
extern "C" void* __real__Znwm(std::size_t);
extern "C" void* __wrap__Znwm(std::size_t size) {
  if(fault == Fault::allocation && size == sizeof(cas::State)) {
    ++allocation_faults;
    throw std::bad_alloc();
  }
  return __real__Znwm(size);
}
struct Held {
  uv_async_t resume{};
  uv_work_t* work = nullptr;
  uv_after_work_cb after = nullptr;
  int status = 0;
  std::latch arrived{1};
} held;
bool is_directory(uv_file fd) {
  struct stat info{};
  return ::fstat(fd, &info) == 0 && S_ISDIR(info.st_mode);
}
extern "C" int __real_uv_queue_work(uv_loop_t*, uv_work_t*, uv_work_cb, uv_after_work_cb);
extern "C" int __wrap_uv_queue_work(uv_loop_t* loop, uv_work_t* work, uv_work_cb body, uv_after_work_cb after) {
  if(fault == Fault::submission) return UV_EAGAIN;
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
extern "C" int __real_uv_fs_fsync(uv_loop_t*, uv_fs_t*, uv_file, uv_fs_cb);
extern "C" int __wrap_uv_fs_fsync(uv_loop_t* loop, uv_fs_t* request, uv_file fd, uv_fs_cb callback) {
  return fault == Fault::sync && is_directory(fd) ? UV_EIO : __real_uv_fs_fsync(loop, request, fd, callback);
}
extern "C" int __real_uv_fs_close(uv_loop_t*, uv_fs_t*, uv_file, uv_fs_cb);
extern "C" int __wrap_uv_fs_close(uv_loop_t* loop, uv_fs_t* request, uv_file fd, uv_fs_cb callback) {
  const bool fail = fault == Fault::close && is_directory(fd);
  const auto code = __real_uv_fs_close(loop, request, fd, callback);
  return fail && code == 0 ? UV_EIO : code;
}
extern "C" int __real_uv_fs_write(uv_loop_t*, uv_fs_t*, uv_file, const uv_buf_t[], unsigned, int64_t, uv_fs_cb);
extern "C" int __wrap_uv_fs_write(uv_loop_t* loop, uv_fs_t* request, uv_file fd, const uv_buf_t buffers[], unsigned count, int64_t offset, uv_fs_cb callback) {
  return fault == Fault::write ? UV_EIO : __real_uv_fs_write(loop, request, fd, buffers, count, offset, callback);
}
std::string read(std::filesystem::path const& path) {
  std::ifstream input(path, std::ios::binary);
  CHECK(input.good());
  return {std::istreambuf_iterator<char>(input), {}};
}
int main() {
  auto pattern = (std::filesystem::temp_directory_path() / "pal-cas-lane-XXXXXX").string();
  uv_fs_t directory{};
  CHECK(uv_fs_mkdtemp(nullptr, &directory, pattern.c_str(), nullptr) == 0);
  const std::filesystem::path root(directory.path);
  uv_fs_req_cleanup(&directory);
  auto path = root / "file";
  auto request = [&](std::optional<std::string> expected, std::string replacement) {
    cas::Request result{{path.string()}, {(root / "locks").string()}, 0, {}, {std::move(replacement)}, false};
    if(expected) result.expected = cas::Bytes{std::move(*expected)};
    return result;
  };
  {
    FileLogicalLane lane(1);
    CHECK(lane.file_registry_commit(request({}, "wrong")).code == Code::invalid);
    CHECK(lane.with_registry_scope([&] {
      auto initial = lane.file_registry_commit(request({}, "before"));
      CHECK(initial.code == Code::ok && initial.value.stage == cas::Stage::none);
      fault = Fault::allocation;
      const auto refused = lane.file_registry_commit(request("before", "wrong"));
      fault = Fault::none;
      CHECK(allocation_faults == 1 && refused.code == Code::allocation_failed && read(path) == "before");
      for(auto fail : {Fault::submission, Fault::write, Fault::sync, Fault::close}) {
        fault = fail;
        auto receipt = lane.file_registry_commit(request(read(path), "after"));
        fault = Fault::none;
        CHECK(receipt.code == Code::ok);
        auto const& result = receipt.value;
        if(fail == Fault::submission) CHECK(result.stage == cas::Stage::submission && !result.applied && read(path) == "before");
        if(fail == Fault::write) CHECK(result.stage == cas::Stage::temporary_write && !result.applied && read(path) == "before");
        if(fail == Fault::sync) CHECK(result.stage == cas::Stage::directory_sync && result.applied && !result.directory_synced && read(path) == "after");
        if(fail == Fault::close) CHECK(result.stage == cas::Stage::directory_close && result.applied && result.directory_synced && read(path) == "after");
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
        auto receipt = lane.file_registry_commit(request("after", "physically-written"));
        CHECK(receipt.code == Code::ok && receipt.value.stage == cas::Stage::none && receipt.value.applied);
      }) == Code::ok);
      returned = true;
    });
    held.arrived.wait(); // Actual backend has returned; its after-work join is withheld.
    CHECK(read(path) == "physically-written" && !returned);
    CHECK(lane.file_scope_snapshot().code == Code::ok); // FF owner is still responsive.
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
  for(auto const& entry : std::filesystem::recursive_directory_iterator(root)) CHECK(entry.path().filename().string().find(".pal-") == std::string::npos);
  std::error_code cleanup;
  std::filesystem::remove_all(root, cleanup);
  CHECK(!cleanup);
}
