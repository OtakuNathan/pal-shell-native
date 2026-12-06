#include "native/io/local_reply_writer.hpp"
#include <atomic>
#include <cstdlib>
#include <new>
#include <poll.h>
#include <unistd.h>
using Writer = pal::shell::io::LocalReplyWriter;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
enum class Fault { none, thread, loop, executor, poll, allocation };
static Fault fault = Fault::none;
static bool inside_loop = false;
static std::atomic<int> allocation_countdown{0};
static unsigned loops = 0, closes = 0;
extern bool deny_executor_allocation;
void* operator new(size_t size, const std::nothrow_t&) noexcept {
  if(allocation_countdown > 0 && --allocation_countdown == 0) return nullptr;
  return ::operator new(size);
}
extern "C" int __real_uv_thread_create(uv_thread_t*, uv_thread_cb, void*);
extern "C" int __real_uv_loop_init(uv_loop_t*);
extern "C" int __real_uv_loop_close(uv_loop_t*);
extern "C" int __real_uv_async_init(uv_loop_t*, uv_async_t*, uv_async_cb);
extern "C" int __real_uv_poll_init_socket(uv_loop_t*, uv_poll_t*, uv_os_sock_t);
extern "C" int __wrap_uv_thread_create(uv_thread_t* t, uv_thread_cb cb, void* p) {
  return fault == Fault::thread ? UV_EAGAIN : __real_uv_thread_create(t, cb, p);
}
extern "C" int __wrap_uv_loop_init(uv_loop_t* loop) {
  if(fault == Fault::loop) return UV_ENOMEM;
  inside_loop = true;
  int code = __real_uv_loop_init(loop);
  inside_loop = false;
  if(!code) { ++loops; if(fault == Fault::allocation) deny_executor_allocation = true; }
  return code;
}
extern "C" int __wrap_uv_loop_close(uv_loop_t* loop) {
  int code = __real_uv_loop_close(loop);
  CHECK(!code); ++closes; return code;
}
extern "C" int __wrap_uv_async_init(uv_loop_t* loop, uv_async_t* async, uv_async_cb cb) {
  if(!inside_loop && fault == Fault::executor) return UV_ENOMEM;
  return __real_uv_async_init(loop, async, cb);
}
extern "C" int __wrap_uv_poll_init_socket(uv_loop_t* loop, uv_poll_t* poll, uv_os_sock_t fd) {
  return fault == Fault::poll ? UV_EBADF : __real_uv_poll_init_socket(loop, poll, fd);
}
int main() {
  using Stage = Writer::InitStage;
  CHECK(std::get<Writer::InitFailure>(Writer::create(-1, 0)).stage == Stage::invalid_limit);
  int sockets[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
  for(int allocation = 1; allocation <= 2; ++allocation) {
    allocation_countdown = allocation;
    CHECK(std::get<Writer::InitFailure>(Writer::create(sockets[0], 1024)).stage == Stage::allocation);
    CHECK(allocation_countdown == 0);
  }
  const Stage stages[] = {Stage::thread, Stage::loop, Stage::executor, Stage::poll, Stage::allocation};
  const Fault faults[] = {Fault::thread, Fault::loop, Fault::executor, Fault::poll, Fault::allocation};
  const int codes[] = {UV_EAGAIN, UV_ENOMEM, UV_ENOMEM, UV_EBADF, 0};
  for(unsigned i = 0; i < 5; ++i) {
    fault = faults[i];
    auto failure = std::get<Writer::InitFailure>(Writer::create(sockets[0], 1024));
    CHECK(failure.stage == stages[i] && failure.code == codes[i]);
    CHECK(loops == closes);
    // Failed initialization neither shuts down nor owns the inherited fd.
    const char value = 'a'; char received = 0;
    CHECK(send(sockets[0], &value, 1, 0) == 1);
    CHECK(recv(sockets[1], &received, 1, 0) == 1 && received == value);
  }
  fault = Fault::none;
  {
    auto created = Writer::create(sockets[0], 1024);
    auto& writer = *std::get<std::unique_ptr<Writer>>(created);
    writer.enqueue({42});
    pollfd readable{sockets[1], POLLIN, 0};
    CHECK(poll(&readable, 1, 5000) == 1);
    unsigned char received = 0;
    CHECK(recv(sockets[1], &received, 1, 0) == 1 && received == 42);
    writer.stop(); writer.stop();
  }
  CHECK(loops == closes && loops == 4);
  close(sockets[0]); close(sockets[1]);
}
