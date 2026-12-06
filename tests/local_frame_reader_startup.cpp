#include "native/io/local_frame_reader.hpp"
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <uv.h>
using namespace pal::shell::io;
#define CHECK(x) do { if(!(x)) { std::fprintf(stderr, "frame startup fixture %d: %s\n", __LINE__, #x); std::abort(); } } while(false)
enum class Fault { none, loop, executor, poll, allocation, arm, body_allocation };
static Fault fault = Fault::none;
static bool inside_loop = false;
static unsigned loops = 0, closes = 0;
extern std::atomic<bool> deny_local_read_allocation;
extern "C" int __real_uv_loop_init(uv_loop_t*);
extern "C" int __real_uv_loop_close(uv_loop_t*);
extern "C" int __real_uv_async_init(uv_loop_t*, uv_async_t*, uv_async_cb);
extern "C" int __real_uv_poll_init_socket(uv_loop_t*, uv_poll_t*, uv_os_sock_t);
extern "C" int __real_uv_poll_start(uv_poll_t*, int, uv_poll_cb);
extern "C" ssize_t __real_recv(int, void*, std::size_t, int);
extern "C" int __wrap_uv_loop_init(uv_loop_t* loop) {
  if(fault == Fault::loop) return UV_ENOMEM;
  inside_loop = true;
  const auto code = __real_uv_loop_init(loop);
  inside_loop = false;
  if(!code) { ++loops; if(fault == Fault::allocation) deny_local_read_allocation = true; }
  return code;
}
extern "C" int __wrap_uv_loop_close(uv_loop_t* loop) {
  const auto code = __real_uv_loop_close(loop);
  CHECK(code == 0); ++closes; return code;
}
extern "C" int __wrap_uv_async_init(uv_loop_t* loop, uv_async_t* handle, uv_async_cb callback) {
  return !inside_loop && fault == Fault::executor ? UV_ENOMEM : __real_uv_async_init(loop, handle, callback);
}
extern "C" int __wrap_uv_poll_init_socket(uv_loop_t* loop, uv_poll_t* poll, uv_os_sock_t fd) {
  return fault == Fault::poll ? UV_EBADF : __real_uv_poll_init_socket(loop, poll, fd);
}
extern "C" int __wrap_uv_poll_start(uv_poll_t* poll, int events, uv_poll_cb callback) {
  return fault == Fault::arm ? UV_EIO : __real_uv_poll_start(poll, events, callback);
}
extern "C" ssize_t __wrap_recv(int fd, void* bytes, std::size_t size, int flags) {
  const auto count = __real_recv(fd, bytes, size, flags);
  if(fault == Fault::body_allocation && size == 4 && count == 4) deny_local_read_allocation = true;
  return count;
}
int main() {
  const Fault faults[] = {Fault::loop, Fault::executor, Fault::poll, Fault::allocation, Fault::arm, Fault::body_allocation, Fault::none};
  const LocalReadEnd ends[] = {LocalReadEnd::loop_failed, LocalReadEnd::executor_failed, LocalReadEnd::poll_failed,
                              LocalReadEnd::allocation_failed, LocalReadEnd::read_failed,
                              LocalReadEnd::allocation_failed, LocalReadEnd::peer_closed};
  for(unsigned i = 0; i < 7; ++i) {
    fault = faults[i];
    int fd[2]; CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    const unsigned char frame[] = {0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 1};
    CHECK(send(fd[1], frame, sizeof(frame), 0) == sizeof(frame));
    CHECK(shutdown(fd[1], SHUT_WR) == 0);
    unsigned calls = 0;
    const auto outcome = serve_local_frames(fd[0], [&](auto, auto) { ++calls; });
    if(outcome.end != ends[i] || outcome.started != (i >= 4))
      std::fprintf(stderr, "fault %u: end %d, started %d, code %d, calls %u\n", i, int(outcome.end), outcome.started, outcome.code, calls);
    CHECK(outcome.end == ends[i] && outcome.started == (i >= 4));
    CHECK(calls == (i == 6 ? 1u : 0u) && loops == closes);
    CHECK(!deny_local_read_allocation && fcntl(fd[0], F_GETFD) >= 0);
    close(fd[0]); close(fd[1]);
  }
  {
    // In checked builds the first allocation includes Lease root preparation.
    // Bare builds reach FF executor setup instead. Both must fail before any
    // frame is dispatched, then allow a fresh owner to read the same bytes.
    fault = Fault::none;
    int fd[2]; CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    const unsigned char frame[] = {0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 1};
    CHECK(send(fd[1], frame, sizeof(frame), 0) == sizeof(frame));
    CHECK(shutdown(fd[1], SHUT_WR) == 0);
    unsigned calls = 0;
    deny_local_read_allocation = true;
    const auto failed = serve_local_frames(fd[0], [&](auto, auto) { ++calls; });
    CHECK(failed.end == LocalReadEnd::allocation_failed && !failed.started && calls == 0);
    CHECK(!deny_local_read_allocation && loops == closes);
    const auto recovered = serve_local_frames(fd[0], [&](auto, auto) { ++calls; });
    CHECK(recovered.started && recovered.end == LocalReadEnd::peer_closed && calls == 1 && loops == closes);
    close(fd[0]); close(fd[1]);
  }
  // A Portal/codec handler exception terminates this connection after its FF
  // read has completed. No second invocation or partial startup handle remains.
  fault = Fault::none;
  int fd[2]; CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
  const unsigned char frame[] = {0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 1};
  CHECK(send(fd[1], frame, sizeof(frame), 0) == sizeof(frame));
  const auto failed = serve_local_frames(fd[0], {});
  CHECK(failed.started && failed.end == LocalReadEnd::handler_failed && loops == closes);
  close(fd[0]); close(fd[1]);
}
