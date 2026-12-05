// Linux linker fixture: inject a short append plus ENOSPC only into a
// private local output file. The benign printf never touches other files.
#include "runtime.h"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
std::atomic<int> pending_fd{-1};
std::atomic<unsigned> faults{0};
constexpr std::string_view fixture = "capture-fixture";
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "capture runtime line %d: %s\n", __LINE__, #x);                                                                                     \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
}
extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int fd, const void* data, size_t size) {
  const auto pending = pending_fd.load(std::memory_order_relaxed);
  if(pending >= 0 && fd == pending) {
    pending_fd.store(-1, std::memory_order_relaxed);
    ++faults;
    errno = ENOSPC;
    return -1;
  }
  if(faults.load(std::memory_order_relaxed) == 0 && size == fixture.size() && std::memcmp(data, fixture.data(), size) == 0) {
    struct stat status{};
    if(fstat(fd, &status) == 0 && S_ISREG(status.st_mode)) {
      auto written = __real_write(fd, data, 4);
      CHECK(written == 4);
      pending_fd.store(fd, std::memory_order_relaxed);
      return written;
    }
  }
  return __real_write(fd, data, size);
}

int main() {
  using portal::pal_shell::Engine;
  using portal::pal_shell::Event;
  Engine engine(1);
  Event received;
  std::latch done{1};
  engine.bind([&](const Event& event) {
    if(event.request == 1) {
      received = event;
      done.count_down();
    }
  });
  engine.run_limited(1, "/bin/sh", "printf capture-fixture", "", false, 5000, 0, 4096, 4096);
  done.wait();
  CHECK(faults == 1);
  CHECK(received.status == "failed" && received.has_returncode);
  CHECK(received.error.starts_with("PTY output file: "));
  CHECK(received.stdout_total == 4 && received.stdout_bytes == "capt");
  CHECK(received.stderr_total == 0 && !received.truncated);
  engine.close();
  CHECK(engine.callback_errors() == 0);
}
