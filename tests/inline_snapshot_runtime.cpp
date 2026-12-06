// Actual Engine: suspend a completed backend read, keep the owner useful,
// retire the original files, enforce bounded admission, then close/drain.
#include "runtime.h"
#include <uv.h>
#include <atomic>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <latch>
#include <limits>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
using portal::pal_shell::Engine;
using portal::pal_shell::Event;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "inline snapshot %d: %s\n", __LINE__, #x);                                                                                          \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
namespace {
constexpr std::string_view bytes = "held-inline";
Engine* route = nullptr;
std::uint64_t session = 0;
std::string output_directory;
std::latch initial{1}, captured{1}, paused{1}, independent{1}, retired{1};
std::atomic<bool> captured_once{false}, joining{false};
bool pause_once = true, release_posted = false;
uv_thread_t owner_thread{};
uv_timer_t timer{};
uv_fs_t* suspended = nullptr;
uv_fs_cb suspended_callback = nullptr;
std::array<unsigned, 600> seen{};
bool read_published = false, terminal_published = false, release_published = false;
}
extern "C" ssize_t __real_read(int, void*, std::size_t);
extern "C" ssize_t __wrap_read(int fd, void* data, std::size_t length) {
  const auto count = __real_read(fd, data, length);
  if(length == 8192 && count == static_cast<ssize_t>(bytes.size()) && std::string_view(static_cast<const char*>(data), bytes.size()) == bytes &&
     !captured_once.exchange(true))
    captured.count_down();
  return count;
}
extern "C" int __real_waitid(idtype_t, id_t, siginfo_t*, int);
extern "C" int __wrap_waitid(idtype_t type, id_t pid, siginfo_t* info, int flags) {
  const int code = __real_waitid(type, pid, info, flags);
  if(!code && info->si_code == CLD_EXITED && info->si_status == 9) independent.count_down();
  return code;
}
extern "C" pid_t __real_waitpid(pid_t, int*, int);
extern "C" pid_t __wrap_waitpid(pid_t pid, int* status, int flags) {
  const auto result = __real_waitpid(pid, status, flags);
  if(result > 0 && !release_posted && !(WIFEXITED(*status) && WEXITSTATUS(*status) == 9)) {
    release_posted = true;
    route->release_output(5, session); // Published after the owner finishes settlement.
  }
  return result;
}
extern "C" int __real_rmdir(const char*);
extern "C" int __wrap_rmdir(const char* path) {
  const int code = __real_rmdir(path);
  if(!code && output_directory == path) retired.count_down();
  return code;
}
extern "C" int __real_uv_thread_join(uv_thread_t*);
extern "C" int __wrap_uv_thread_join(uv_thread_t* thread) {
  auto caller = uv_thread_self();
  if(suspended && !uv_thread_equal(&caller, &owner_thread)) joining.store(true, std::memory_order_release);
  return __real_uv_thread_join(thread);
}
extern "C" int __real_uv_fs_read(uv_loop_t*, uv_fs_t*, uv_file, const uv_buf_t[], unsigned, std::int64_t, uv_fs_cb);
extern "C" int __wrap_uv_fs_read(uv_loop_t* loop, uv_fs_t* request, uv_file fd, const uv_buf_t buffers[], unsigned count, std::int64_t offset,
                                 uv_fs_cb callback) {
  if(pause_once && count == 1 && offset == 0 && buffers[0].len == bytes.size()) {
    pause_once = false;
    owner_thread = uv_thread_self();
    suspended_callback = callback;
    return __real_uv_fs_read(loop, request, fd, buffers, count, offset, [](uv_fs_t* request) {
      CHECK(request->result == static_cast<std::int64_t>(bytes.size()));
      suspended = request;
      CHECK(uv_timer_init(request->loop, &timer) == 0);
      CHECK(uv_timer_start(
                &timer,
                [](uv_timer_t* timer) {
                  if(!joining.load(std::memory_order_acquire)) return;
                  uv_timer_stop(timer);
                  uv_close(reinterpret_cast<uv_handle_t*>(timer), nullptr);
                  suspended_callback(suspended);
                },
                1, 1) == 0);
      paused.count_down();
    });
  }
  return __real_uv_fs_read(loop, request, fd, buffers, count, offset, callback);
}
int main() {
  alarm(25);
  char root_name[] = "/tmp/pal-inline-snapshot-XXXXXX";
  CHECK(mkdtemp(root_name));
  const std::filesystem::path root(root_name), gate = root / "start";
  CHECK(mkfifo(gate.c_str(), 0600) == 0);
  Engine engine(2, 0, 0, root.string());
  route = &engine;
  engine.bind([&](const Event& event) {
    if(event.request < seen.size()) ++seen[event.request];
    if(event.request == 1) {
      CHECK(event.status == "running" && event.inline_output && event.stdout_bytes.empty());
      session = event.session;
      output_directory = std::filesystem::path(event.stdout_path).parent_path();
      initial.count_down();
    } else if(event.request == 2) {
      CHECK(!read_published && event.status == "running" && event.stdout_bytes == bytes && event.stderr_bytes.empty());
      read_published = true;
    } else if(event.request == 3) {
      CHECK(read_published && event.stdout_bytes == bytes);
    } else if(event.request == 4) {
      CHECK(read_published && event.status == "exited" && event.has_returncode && event.returncode == 9);
    } else if(event.request == 5) {
      CHECK(read_published && terminal_published && event.status == "output_released");
      release_published = true;
    } else if(!event.request) {
      CHECK(read_published && event.event_kind == "terminal" && event.stdout_bytes == bytes && event.status == "cancelled");
      terminal_published = true;
    } else CHECK(event.request >= 100 && event.request < 500 && event.status == "rejected");
  });
  engine.run_limited(1, "/bin/sh", "read go < '" + gate.string() + "'; printf held-inline; sleep 30", "", false, 0, 0, 64, 65536);
  initial.wait();
  CHECK(session);
  const int writer = open(gate.c_str(), O_WRONLY | O_CLOEXEC);
  CHECK(writer >= 0 && write(writer, "go\n", 3) == 3 && close(writer) == 0);
  captured.wait();
  engine.read(2, session, 0);
  paused.wait();
  engine.terminate(3, session);
  engine.run(4, "/bin/sh", "exit 9", "", false, 5000, 0, 64);
  independent.wait();
  retired.wait();
  unsigned accepted = 0, rejected = 0;
  for(unsigned request = 100; request < 500; ++request) {
    if(engine.try_read(request, std::numeric_limits<std::uint64_t>::max(), 0).accepted()) ++accepted;
    else ++rejected;
  }
  CHECK(accepted == 253 && rejected == 147); // Four responses already retain credits.
  engine.close();                            // The timer releases the read only after this enters physical join.
  CHECK(read_published && terminal_published && release_published && seen[0] == 1);
  for(unsigned request : {1, 2, 3, 4, 5}) CHECK(seen[request] == 1);
  unsigned responses = 0;
  for(unsigned request = 100; request < 500; ++request) {
    CHECK(seen[request] <= 1);
    responses += seen[request];
  }
  CHECK(responses == accepted && engine.callback_errors() == 0);
  std::filesystem::remove_all(root);
}
