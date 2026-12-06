// Actual Engine: bounded concurrent reads, owner progress, output retirement
// during suspended reads, and close waiting for every independent descriptor.
#include "runtime.h"
#include <uv.h>
#include <array>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <limits>
#include <string_view>
using portal::pal_shell::Engine;
using portal::pal_shell::Event;
#define CHECK(x) do { if(!(x)) { std::fprintf(stderr, "chunk runtime %d: %s\n", __LINE__, #x); std::abort(); } } while(false)
struct Held { uv_fs_t* request = nullptr; uv_fs_cb callback = nullptr; };
std::array<Held, 32> held;
std::array<Held, 32> submitted;
unsigned submitted_count = 0;
unsigned held_count = 0;
bool published = false, starting = false, output_released = false;
std::atomic<bool> close_started{false};
Engine* route = nullptr;
uv_timer_t timer{};
void maybe_start() {
  if(published && held_count == held.size() && !starting) {
    starting = true;
    route->acquire_write(1000); // Must execute on the owner while all reads await.
  }
}
extern "C" int __real_uv_fs_read(uv_loop_t*, uv_fs_t*, uv_file, const uv_buf_t[], unsigned, std::int64_t, uv_fs_cb);
extern "C" int __wrap_uv_fs_read(uv_loop_t* loop, uv_fs_t* request, uv_file fd, const uv_buf_t buffers[], unsigned count, std::int64_t offset, uv_fs_cb callback) {
  CHECK(callback && submitted_count < submitted.size());
  // Store the callback before submission. This fixture uses one owner lane;
  // no mutable state is read from the libuv filesystem worker threads.
  submitted[submitted_count++] = {request, callback};
  return __real_uv_fs_read(loop, request, fd, buffers, count, offset, [](uv_fs_t* request) {
    CHECK(request->result == 11 && held_count < held.size());
    auto original = std::find_if(submitted.begin(), submitted.begin() + submitted_count,
                                 [request](auto item) { return item.request == request; });
    CHECK(original != submitted.begin() + submitted_count);
    held[held_count++] = *original;
    maybe_start();
  });
}
int main() {
  Engine engine(1);
  route = &engine;
  Event process;
  std::latch ready{1}, closing{1};
  unsigned received = 0, rejected = 0;
  engine.bind([&](const Event& event) {
    if(event.request == 1) { process = event; ready.count_down(); }
    else if(event.request >= 2 && event.request < 42) {
      if(event.status == "rejected") {
        CHECK(event.error.starts_with("output_unavailable: retained output read capacity"));
        ++rejected;
      } else {
        CHECK(output_released && event.status == "output_read" && event.output == process.output && event.inline_output);
        CHECK(event.stdout_bytes == "native-read" && event.stderr_bytes.empty());
        ++received;
      }
    } else if(event.request == 999) { published = true; maybe_start(); }
    else if(event.request == 1000) {
      CHECK(held_count == 32 && rejected == 8);
      engine.release_output(1001, process.output);
    } else if(event.request == 1001) {
      CHECK(event.status == "output_released");
      output_released = true;
      CHECK(uv_timer_init(held[0].request->loop, &timer) == 0);
      CHECK(uv_timer_start(&timer, [](uv_timer_t* timer) {
        if(!close_started.load(std::memory_order_acquire)) return;
        uv_timer_stop(timer);
        uv_close(reinterpret_cast<uv_handle_t*>(timer), nullptr);
        for(auto item : held) item.callback(item.request);
      }, 1, 1) == 0);
      closing.count_down();
    } else CHECK(false);
  });
  engine.run(1, "/bin/sh", "printf native-read; exit 7", "", false, 5000, 0, 0);
  ready.wait();
  CHECK(process.status == "exited" && process.has_returncode && process.returncode == 7 && process.output);
  CHECK(!engine.try_read_output_chunk(2, process.output, false, 0, 256 * 1024 + 1).accepted());
  CHECK(!engine.try_read_output_chunk(2, process.output, false, std::numeric_limits<std::uint64_t>::max(), 1).accepted());
  for(unsigned request = 2; request < 42; ++request) engine.read_output_chunk(request, process.output, false, 0, 11);
  engine.acquire_write(999);
  closing.wait();
  close_started.store(true, std::memory_order_release);
  engine.close();
  CHECK(received == 32 && rejected == 8 && engine.callback_errors() == 0);
}
