#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <flow/flow.h>
#include <extension/external_async_awaitable.h>
#include <uv.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <future>
#include <new>
#include <vector>
#include "rpc_transport.h"

#define CHECK(x) do { if(!(x)) { std::fprintf(stderr, "check failed at line %d: %s\n", __LINE__, #x); std::abort(); } } while(false)
static std::atomic<unsigned> fail_after{0}, fault_hits{0};
#ifdef RPC_TEST_ALLOC_WRAP
extern "C" void* __real__Znwm(std::size_t);
extern "C" void* __wrap__Znwm(std::size_t size) {
  if(fail_after.load() && fail_after.fetch_sub(1) == 1) { ++fault_hits; throw std::bad_alloc(); }
  return __real__Znwm(size);
}
#endif

struct Events { std::array<unsigned, 64> responses{}; unsigned frames = 0, closed = 0; };
static PyObject* receive(PyObject* self, PyObject* args) {
  auto* events = static_cast<Events*>(PyCapsule_GetPointer(self, "test.events"));
  const char *kind, *error; PyObject* value;
  if(!events || !PyArg_ParseTuple(args, "sOs", &kind, &value, &error)) return nullptr;
  if(std::strcmp(kind, "response") == 0) {
    CHECK(PyBytes_Check(value));
    auto* bytes = reinterpret_cast<const unsigned char*>(PyBytes_AS_STRING(value));
    const auto size = PyBytes_GET_SIZE(value);
    CHECK(size >= 8);
    std::uint64_t id = 0;
    for(int i = 0; i < 8; ++i) id = (id << 8) | bytes[i];
    CHECK(id < events->responses.size());
    ++events->responses[id];
  } else if(std::strcmp(kind, "closed") == 0) ++events->closed;
  else if(std::strcmp(kind, "frame") == 0) ++events->frames;
  Py_RETURN_NONE;
}
static PyMethodDef receive_def = {"receive", receive, METH_VARARGS, nullptr};
static void nonblocking(int fd) { CHECK(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) == 0); }
static void response(int fd, std::uint64_t id) {
  std::array<unsigned char, 13> frame{0, 0, 0, 9};
  for(int i = 0; i < 8; ++i) frame[4+i] = static_cast<unsigned char>(id >> ((7-i)*8));
  frame[12] = 'x';
#ifdef MSG_NOSIGNAL
  constexpr int flags = MSG_NOSIGNAL;
#else
  constexpr int flags = 0;
#endif
  CHECK(::send(fd, frame.data(), frame.size(), flags) == static_cast<ssize_t>(frame.size()));
}
int main() {
#ifdef RPC_TEST_ALLOC_WRAP
  constexpr bool allocation_fault = true;
#else
  constexpr bool allocation_fault = false;
#endif
  PyConfig config;
  PyConfig_InitIsolatedConfig(&config);
  config.site_import = 0;
  CHECK(!PyStatus_Exception(Py_InitializeFromConfig(&config)));
  PyConfig_Clear(&config);
  Events events;
  auto* state = PyCapsule_New(&events, "test.events", nullptr);
  auto* callback = PyCFunction_New(&receive_def, state);
  CHECK(callback);
  int sockets[2]; CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
  nonblocking(sockets[0]); nonblocking(sockets[1]);
  shell_transport::Loop loop;
  std::promise<void> checked;
  auto done = checked.get_future();
  auto* saved = PyEval_SaveThread();
  loop.post([&] {
    const auto cid = loop.next_channel_id.fetch_add(1, std::memory_order_relaxed);
    auto* entry = loop.add_channel(cid, std::make_unique<shell_transport::Channel>(&loop, cid, sockets[0], callback));
    auto* channel = entry->owner.get();
    channel->start();
    shell_transport::start_request(channel, 1, {'q'}, 1000);
    channel->cancel(1); channel->cancel(1);
    CHECK(channel->requests.empty() && channel->retired && channel->retired->lifecycle.delivered());
    channel->tick(); CHECK(!channel->retired);
    shell_transport::start_request(channel, 2, {'q'}, 1000);
    response(sockets[1], 2);
    channel->progress(0, UV_READABLE);
    CHECK(channel->requests.empty());
    channel->tick(); CHECK(!channel->retired);
    response(sockets[1], 2); // late duplicate becomes an unclaimed frame
    channel->progress(0, UV_READABLE);
    shell_transport::start_request(channel, 3, {'q'}, 1000);
    channel->requests.at(3)->deadline = 0;
    channel->tick(); channel->tick(); channel->cancel(3);
    CHECK(channel->requests.empty() && !channel->retired);
    // Sweep admission/FF setup/send allocations. Every admitted or rejected
    // call must produce one result, and surviving nodes remain cancellable.
    for(unsigned fault = 1; fault <= 12; ++fault) {
      shell_transport::Buffer payload{'q'};
      fail_after = allocation_fault ? fault : 0;
      shell_transport::start_request(channel, 40 + fault, std::move(payload), 1000);
      fail_after = 0;
      channel->cancel(40 + fault);
      channel->tick();
      CHECK(channel->requests.empty() && !channel->retired);
    }
    for(unsigned id = 4; id <= 35; ++id) shell_transport::start_request(channel, id, {'q'}, 1000);
    shell_transport::start_request(channel, 36, {'q'}, 1000);
    CHECK(channel->requests.size() == 32);
    channel->finish("test shutdown");
    CHECK(channel->requests.empty());
    checked.set_value();
  });
  CHECK(done.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  loop.close();
  PyEval_RestoreThread(saved);
  CHECK(events.closed == 1 && events.frames == 1 && loop.channels.empty());
  for(unsigned id = 1; id <= 36; ++id) CHECK(events.responses[id] == 1);
  for(unsigned id = 41; id <= 52; ++id) CHECK(events.responses[id] == 1);
  close(sockets[0]); close(sockets[1]);

  // Failure while constructing an incoming frame must retain all admitted
  // awaiters until finish settles them, rather than destroying a borrowed node.
  shell_transport::Loop fault_loop;
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
  nonblocking(sockets[0]); nonblocking(sockets[1]);
  std::promise<void> fault_checked;
  auto fault_done = fault_checked.get_future();
  saved = PyEval_SaveThread();
  fault_loop.post([&] {
    const auto fcid = fault_loop.next_channel_id.fetch_add(1, std::memory_order_relaxed);
    auto* entry = fault_loop.add_channel(fcid, std::make_unique<shell_transport::Channel>(&fault_loop, fcid, sockets[0], callback));
    auto* channel = entry->owner.get();
    channel->start();
    shell_transport::start_request(channel, 40, {'q'}, 1000);
    response(sockets[1], 40);
    fail_after = allocation_fault ? 1 : 0;
    channel->progress(0, UV_READABLE);
    CHECK(!fail_after.load() && channel->requests.empty());
    if(allocation_fault) CHECK(channel->lifecycle.closing_or_closed());
    else channel->finish("test shutdown");
    fault_checked.set_value();
  });
  CHECK(fault_done.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  fault_loop.close();
  PyEval_RestoreThread(saved);
  CHECK(events.responses[40] == 1 && events.closed == 2 && fault_loop.channels.empty());
  close(sockets[0]); close(sockets[1]);
  Py_DECREF(callback); Py_DECREF(state);
  CHECK(Py_FinalizeEx() == 0);
  unsigned results = 0;
  for(auto count : events.responses) results += count;
  CHECK(results == 49 && (!allocation_fault || fault_hits >= 3));
  std::printf("%u request results, %u allocation faults\n", results, fault_hits.load());
}
