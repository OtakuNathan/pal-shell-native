// Real passive file I/O and physical close on one FF/libuv owner lane.
#include "native/io/async_output_chunk.hpp"
#include <cstdio>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
using namespace pal::shell::io;
namespace ff = flux_foundry;
#define CHECK(x) do { if(!(x)) { std::fprintf(stderr, "output chunk %d: %s\n", __LINE__, #x); std::abort(); } } while(false)
enum class Fault { none, allocation, open, inspect, read, partial, close_submit, close_result };
Fault fault = Fault::none;
unsigned opens = 0, closes = 0, reads = 0, injected = 0;
uv_fs_cb close_callback = nullptr;
bool deny_awaitable = false;
constexpr auto allocation_size = ff::detail::alloc_size(sizeof(OutputChunkAwaitable), alignof(OutputChunkAwaitable));
extern "C" void* __real_malloc(std::size_t) noexcept;
extern "C" void* __wrap_malloc(std::size_t size) noexcept {
  if(deny_awaitable && size == allocation_size) { deny_awaitable = false; ++injected; return nullptr; }
  return __real_malloc(size);
}
extern "C" int __real_posix_memalign(void**, std::size_t, std::size_t) noexcept;
extern "C" int __wrap_posix_memalign(void** pointer, std::size_t align, std::size_t size) noexcept {
  if(deny_awaitable && size == allocation_size) { deny_awaitable = false; ++injected; return ENOMEM; }
  return __real_posix_memalign(pointer, align, size);
}
extern "C" int __real_uv_fs_open(uv_loop_t*, uv_fs_t*, const char*, int, int, uv_fs_cb);
extern "C" int __wrap_uv_fs_open(uv_loop_t* loop, uv_fs_t* request, const char* path, int flags, int mode, uv_fs_cb callback) {
  if(fault == Fault::open) { ++injected; return UV_EMFILE; }
  ++opens;
  return __real_uv_fs_open(loop, request, path, flags, mode, callback);
}
extern "C" int __real_uv_fs_fstat(uv_loop_t*, uv_fs_t*, uv_file, uv_fs_cb);
extern "C" int __wrap_uv_fs_fstat(uv_loop_t* loop, uv_fs_t* request, uv_file fd, uv_fs_cb callback) {
  if(fault == Fault::inspect) { ++injected; return UV_EIO; }
  return __real_uv_fs_fstat(loop, request, fd, callback);
}
extern "C" int __real_uv_fs_read(uv_loop_t*, uv_fs_t*, uv_file, const uv_buf_t[], unsigned, std::int64_t, uv_fs_cb);
extern "C" int __wrap_uv_fs_read(uv_loop_t* loop, uv_fs_t* request, uv_file fd, const uv_buf_t buffers[], unsigned count, std::int64_t offset, uv_fs_cb callback) {
  ++reads;
  if(fault == Fault::read || (fault == Fault::partial && reads == 2)) { ++injected; return UV_EIO; }
  if(fault == Fault::partial && reads == 1) {
    CHECK(count == 1 && buffers[0].len > 3);
    auto partial = buffers[0];
    partial.len = 3;
    return __real_uv_fs_read(loop, request, fd, &partial, 1, offset, callback);
  }
  return __real_uv_fs_read(loop, request, fd, buffers, count, offset, callback);
}
extern "C" int __real_uv_fs_close(uv_loop_t*, uv_fs_t*, uv_file, uv_fs_cb);
extern "C" int __wrap_uv_fs_close(uv_loop_t* loop, uv_fs_t* request, uv_file fd, uv_fs_cb callback) {
  if(callback && fault == Fault::close_submit) { ++injected; return UV_ENOMEM; }
  ++closes;
  if(callback && fault == Fault::close_result) {
    close_callback = callback;
    return __real_uv_fs_close(loop, request, fd, [](uv_fs_t* request) {
      CHECK(request->result == 0);
      ++injected;
      request->result = UV_EIO; // Actual close happened; its receipt is uncertain.
      close_callback(request);
    });
  }
  return __real_uv_fs_close(loop, request, fd, callback);
}
struct Receiver {
  using value_type = OutputChunkResult;
  ff::uv_executor* executor;
  OutputChunkReceipt* receipt;
  bool* progressed;
  unsigned* completions;
  void emplace(value_type&& value) noexcept {
    CHECK((fault == Fault::open || fault == Fault::allocation || *progressed) && ++*completions == 1);
    if(value.has_error()) {
      CHECK(fault == Fault::allocation && value.error().code == ff::flow_error_code::awaitable_create_failed);
      *receipt = {{}, UV_ENOMEM};
    } else *receipt = consume_output_chunk(std::move(value).value());
    executor->close();
  }
};
OutputChunkReceipt run(const std::string& path, std::uint64_t offset, std::size_t length, Fault fail = Fault::none) {
  fault = fail;
  opens = closes = reads = injected = 0;
  uv_loop_t loop{};
  CHECK(uv_loop_init(&loop) == 0);
  OutputChunkReceipt receipt;
  unsigned completions = 0;
  bool progressed = false;
  std::array<void*, 2048> exhausted{};
  std::size_t exhausted_count = 0;
  {
    ff::uv_executor executor(std::nothrow, &loop, 8);
    CHECK(executor.error() == 0);
    auto blueprint = output_chunk_blueprint(&executor);
    auto runner = ff::make_fast_runner_view(blueprint, Receiver{&executor, &receipt, &progressed, &completions});
    ff::task_wrapper_sbo progress([&]() noexcept { progressed = true; });
    CHECK(executor.try_dispatch_batch(&progress, 1) == 1);
    OutputChunkJob job{&loop, path, offset, length};
    if(fail == Fault::allocation) {
      // Exercise the actual FF allocator: exhaust its shared static pool,
      // then reject the awaitable's backing allocation. Run before any
      // successful awaitable has populated this thread's identity cache.
      while(auto* value = ff::detail::get_pool().allocate(allocation_size)) {
        CHECK(exhausted_count < exhausted.size());
        exhausted[exhausted_count++] = value;
      }
    }
    deny_awaitable = fail == Fault::allocation;
    runner(std::move(job));
    uv_run(&loop, UV_RUN_DEFAULT);
    CHECK(completions == 1 && progressed);
  }
  CHECK(uv_loop_close(&loop) == 0);
  for(std::size_t i = 0; i < exhausted_count; ++i) ff::detail::get_pool().deallocate(exhausted[i]);
  CHECK(!deny_awaitable && (fail == Fault::none || injected == 1));
  return receipt;
}
int main() {
  alarm(25);
  char directory[] = "/tmp/pal-output-chunk-XXXXXX";
  CHECK(mkdtemp(directory));
  const auto root = std::filesystem::path(directory);
  const auto path = (root / "bytes").string();
  std::string bytes(512 * 1024, '\0');
  for(std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<char>(i * 53);
  { std::ofstream file(path, std::ios::binary); file.write(bytes.data(), bytes.size()); CHECK(file.good()); }
  auto result = run(path, 0, 11, Fault::allocation);
  CHECK(result.error == UV_ENOMEM && result.bytes.empty() && opens == 0 && closes == 0);
  result = run(path, 19, 256 * 1024);
  CHECK(result.error == 0 && result.bytes == bytes.substr(19, 256 * 1024) && opens == 1 && closes == 1);
  result = run(path, bytes.size(), 0);
  CHECK(result.error == 0 && result.bytes.empty() && reads == 0 && closes == 1);
  result = run(path, bytes.size() - 2, 3);
  CHECK(result.error == UV_EIO && result.bytes.empty() && closes == 1);
  result = run(path + ".missing", 0, 1);
  CHECK(result.error == UV_ENOENT && result.bytes.empty() && closes == 0);
  result = run(root.string(), 0, 1);
  CHECK(result.error && result.bytes.empty() && closes == 1);
  const auto symlink = root / "link";
  std::filesystem::create_symlink(path, symlink);
  result = run(symlink.string(), 0, 1);
  CHECK(result.error && closes == 0);
  const auto fifo = root / "fifo";
  CHECK(mkfifo(fifo.c_str(), 0600) == 0);
  result = run(fifo.string(), 0, 1);
  CHECK(result.error && closes == 1); // O_NONBLOCK prevents FIFO-open deadlock.
  for(const auto fail : {Fault::open, Fault::inspect, Fault::read, Fault::partial, Fault::close_submit, Fault::close_result}) {
    result = run(path, 0, 11, fail);
    CHECK(result.error && result.bytes.empty() && closes == (fail == Fault::open || fail == Fault::allocation ? 0u : 1u));
  }
  std::filesystem::remove_all(root);
}
