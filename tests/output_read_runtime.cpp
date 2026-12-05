// Linux linker fault fixture on a private local output descriptor.
// A passive read failure must not rewrite the actual process result.
#include "runtime.h"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <latch>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
constexpr std::string_view fixture = "inline-fixture";
std::atomic<int> pending_fd{-1};
std::atomic<unsigned> faults{0};
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "output read runtime line %d: %s\n", __LINE__, #x);                                                                                 \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
}
extern "C" ssize_t __real_pread(int, void*, size_t, off_t);
extern "C" ssize_t __wrap_pread(int fd, void* data, size_t size, off_t offset) {
  const auto pending = pending_fd.load(std::memory_order_relaxed);
  if(pending >= 0 && fd == pending && offset == 3) {
    pending_fd.store(-1, std::memory_order_relaxed);
    ++faults;
    errno = EIO;
    return -1;
  }
  if(faults.load(std::memory_order_relaxed) == 0 && size == fixture.size() && offset == 0) {
    struct stat status{};
    if(fstat(fd, &status) == 0 && S_ISREG(status.st_mode) && status.st_size == static_cast<off_t>(fixture.size())) {
      auto count = __real_pread(fd, data, 3, 0);
      CHECK(count == 3 && std::string_view(static_cast<const char*>(data), 3) == fixture.substr(0, 3));
      pending_fd.store(fd, std::memory_order_relaxed);
      return count;
    }
  }
  return __real_pread(fd, data, size, offset);
}

void run_case(bool stderr_case) {
  using portal::pal_shell::Engine;
  using portal::pal_shell::Event;
  pending_fd.store(-1, std::memory_order_relaxed);
  faults.store(0, std::memory_order_relaxed);
  Engine engine(1);
  Event received;
  std::latch done{1};
  engine.bind([&](const Event& event) {
    if(event.request == 1) {
      received = event;
      done.count_down();
    }
  });
  const std::string command = stderr_case ? "printf stable; printf inline-fixture >&2; exit 7" : "printf inline-fixture";
  engine.run(1, "/bin/sh", command, "", false, 5000, 0, 4096);
  done.wait();
  CHECK(faults == 1);
  CHECK(received.status == "exited" && received.has_returncode && received.returncode == (stderr_case ? 7 : 0) && received.error.empty());
  CHECK(received.observation_error.starts_with(stderr_case ? "stderr inline observation: " : "stdout inline observation: "));
  CHECK(!received.inline_output && received.stdout_bytes.empty() && received.stderr_bytes.empty());
  CHECK(received.stdout_total == (stderr_case ? 6 : fixture.size()) && received.stderr_total == (stderr_case ? fixture.size() : 0) && received.output != 0);
  int fd = open((stderr_case ? received.stderr_path : received.stdout_path).c_str(), O_RDONLY | O_CLOEXEC);
  CHECK(fd >= 0);
  char bytes[32]{};
  CHECK(__real_pread(fd, bytes, fixture.size(), 0) == static_cast<ssize_t>(fixture.size()));
  CHECK(std::string_view(bytes, fixture.size()) == fixture && close(fd) == 0);
  if(stderr_case) {
    fd = open(received.stdout_path.c_str(), O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0 && __real_pread(fd, bytes, 6, 0) == 6);
    CHECK(std::string_view(bytes, 6) == "stable" && close(fd) == 0);
  }
  engine.close();
  CHECK(engine.callback_errors() == 0);
}
int main() {
  run_case(false);
  run_case(true);
}
