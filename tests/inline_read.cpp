// Passive FF I/O on independently owned descriptors; no Engine/process route.
#include "native/io/async_inline_read.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
using namespace pal::shell::io;
namespace ff = flux_foundry;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "inline read %d: %s\n", __LINE__, #x);                                                                                              \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
enum class Fault { none, allocation, out, err, partial, close_submit, close_receipt };
Fault fault;
int output_fd = -1, error_fd = -1;
unsigned read_calls = 0, close_calls = 0, injected = 0;
bool deny = false;
uv_fs_cb close_callback = nullptr;
constexpr auto allocation_size = ff::detail::alloc_size(sizeof(InlineReadAwaitable), alignof(InlineReadAwaitable));
extern "C" void* __real_malloc(std::size_t) noexcept;
extern "C" void* __wrap_malloc(std::size_t size) noexcept {
  if(deny && size == allocation_size) {
    deny = false;
    ++injected;
    return nullptr;
  }
  return __real_malloc(size);
}
extern "C" int __real_posix_memalign(void**, std::size_t, std::size_t) noexcept;
extern "C" int __wrap_posix_memalign(void** pointer, std::size_t align, std::size_t size) noexcept {
  if(deny && size == allocation_size) {
    deny = false;
    ++injected;
    return ENOMEM;
  }
  return __real_posix_memalign(pointer, align, size);
}
extern "C" int __real_uv_fs_read(uv_loop_t*, uv_fs_t*, uv_file, const uv_buf_t[], unsigned, std::int64_t, uv_fs_cb);
extern "C" int __wrap_uv_fs_read(uv_loop_t* loop, uv_fs_t* request, uv_file fd, const uv_buf_t buffers[], unsigned count, std::int64_t offset,
                                 uv_fs_cb callback) {
  ++read_calls;
  CHECK(count == 1 && buffers[0].len <= 256 * 1024 && callback);
  if((fault == Fault::out && fd == output_fd) || (fault == Fault::err && fd == error_fd) || (fault == Fault::partial && read_calls == 2)) {
    ++injected;
    return UV_EIO;
  }
  if(fault == Fault::partial && read_calls == 1) {
    CHECK(buffers[0].len > 3);
    auto buffer = buffers[0];
    buffer.len = 3;
    return __real_uv_fs_read(loop, request, fd, &buffer, 1, offset, callback);
  }
  return __real_uv_fs_read(loop, request, fd, buffers, count, offset, callback);
}
extern "C" int __real_uv_fs_close(uv_loop_t*, uv_fs_t*, uv_file, uv_fs_cb);
extern "C" int __wrap_uv_fs_close(uv_loop_t* loop, uv_fs_t* request, uv_file fd, uv_fs_cb callback) {
  if(fd == output_fd && callback && fault == Fault::close_submit) {
    ++injected;
    return UV_ENOMEM;
  }
  ++close_calls;
  if(fd == output_fd && callback && fault == Fault::close_receipt) {
    close_callback = callback;
    return __real_uv_fs_close(loop, request, fd, [](uv_fs_t* request) {
      CHECK(request->result == 0);
      request->result = UV_EIO;
      ++injected;
      close_callback(request);
    });
  }
  return __real_uv_fs_close(loop, request, fd, callback);
}
struct Receiver {
  using value_type = InlineReadResult;
  ff::uv_executor* executor;
  InlineReadReceipt* receipt;
  unsigned* completions;
  void emplace(value_type&& value) noexcept {
    CHECK(++*completions == 1);
    if(value.has_error()) {
      CHECK(fault == Fault::allocation && value.error().code == ff::flow_error_code::awaitable_create_failed);
      *receipt = {{}, {}, InlineReadFailure{false, UV_ENOMEM}};
    } else *receipt = consume_inline_read(std::move(value).value());
    executor->close();
  }
};
int file(const std::string& bytes) {
  char path[] = "/tmp/pal-inline-read-XXXXXX";
  const int descriptor = mkstemp(path);
  CHECK(descriptor >= 0 && unlink(path) == 0);
  CHECK(write(descriptor, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
  return descriptor;
}
InlineReadReceipt run(const std::string& out, const std::string& err, Fault fail = Fault::none, unsigned extra = 0) {
  fault = fail;
  read_calls = close_calls = injected = 0;
  const int original_out = file(out), original_err = file(err);
  auto duplicate = duplicate_inline_descriptor(original_out);
  auto duplicate_error = duplicate_inline_descriptor(original_err);
  CHECK(std::holds_alternative<InlineDescriptor>(duplicate) && std::holds_alternative<InlineDescriptor>(duplicate_error));
  output_fd = std::get<InlineDescriptor>(duplicate).get();
  error_fd = std::get<InlineDescriptor>(duplicate_error).get();
  CHECK((fcntl(output_fd, F_GETFD) & FD_CLOEXEC) && (fcntl(error_fd, F_GETFD) & FD_CLOEXEC));
  uv_loop_t loop{};
  CHECK(uv_loop_init(&loop) == 0);
  InlineReadReceipt receipt;
  unsigned completions = 0;
  std::array<void*, 2048> exhausted{};
  std::size_t held = 0;
  {
    ff::uv_executor executor(std::nothrow, &loop, 8);
    CHECK(executor.error() == 0);
    auto blueprint = inline_read_blueprint(&executor);
    auto runner = ff::make_fast_runner_view(blueprint, Receiver{&executor, &receipt, &completions});
    InlineSources sources{std::get<InlineDescriptor>(std::move(duplicate)), std::get<InlineDescriptor>(std::move(duplicate_error)), out.size() + extra,
                          err.size()};
    InlineReadJob job{&loop, std::move(sources)};
    if(fail == Fault::allocation)
      while(auto* value = ff::detail::get_pool().allocate(allocation_size)) {
        CHECK(held < exhausted.size());
        exhausted[held++] = value;
      }
    deny = fail == Fault::allocation;
    runner(std::move(job));
    uv_run(&loop, UV_RUN_DEFAULT);
    CHECK(completions == 1 && !deny);
  }
  CHECK(uv_loop_close(&loop) == 0);
  for(std::size_t i = 0; i < held; ++i) ff::detail::get_pool().deallocate(exhausted[i]);
  CHECK(fcntl(output_fd, F_GETFD) == -1 && errno == EBADF);
  CHECK(fcntl(error_fd, F_GETFD) == -1 && errno == EBADF);
  CHECK(lseek(original_out, 0, SEEK_CUR) == static_cast<off_t>(out.size()));
  CHECK(lseek(original_err, 0, SEEK_CUR) == static_cast<off_t>(err.size()));
  CHECK(close(original_out) == 0 && close(original_err) == 0);
  CHECK(fail == Fault::none || injected == 1);
  return receipt;
}
int main() {
  alarm(25);
  auto invalid = duplicate_inline_descriptor(-1);
  CHECK(std::get<std::error_code>(invalid) == std::error_code(EBADF, std::generic_category()));
  auto value = run("abc", "err", Fault::allocation);
  CHECK(value.failure && value.out.empty() && value.err.empty() && close_calls == 0);
  std::string out(256 * 1024 + 17, '\0');
  for(std::size_t i = 0; i < out.size(); ++i) out[i] = static_cast<char>(i * 79);
  value = run(out, "stderr");
  CHECK(!value.failure && value.out == out && value.err == "stderr" && read_calls == 3 && close_calls == 2);
  value = run("", "");
  CHECK(!value.failure && value.out.empty() && value.err.empty() && read_calls == 0 && close_calls == 2);
  value = run("out", "err", Fault::none, 1);
  CHECK(value.failure && !value.failure->error_stream && value.failure->code == UV_EIO && value.out.empty() && value.err.empty() && close_calls == 2);
  for(const auto fail : {Fault::out, Fault::err, Fault::partial, Fault::close_submit, Fault::close_receipt}) {
    value = run("abcdef", "stderr", fail);
    CHECK(value.failure && value.failure->error_stream == (fail == Fault::err) && value.out.empty() && value.err.empty() && close_calls == 2);
    CHECK(value.failure->closing == (fail == Fault::close_submit || fail == Fault::close_receipt));
  }
}
