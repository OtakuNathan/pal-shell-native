// Local passive metadata fault on a private output file.
#include "runtime.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <latch>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
constexpr std::string_view fixture = "size-fixture";
std::atomic<unsigned> faults{0};
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "size runtime line %d: %s\n", __LINE__, #x);                                                                                        \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
}
extern "C" int __real_fstat(int, struct stat*);
extern "C" int __wrap_fstat(int fd, struct stat* status) {
  auto rc = __real_fstat(fd, status);
  if(!rc && !faults.load(std::memory_order_relaxed) && S_ISREG(status->st_mode) && status->st_size == static_cast<off_t>(fixture.size())) {
    ++faults;
    errno = EIO;
    return -1;
  }
  return rc;
}
int main() {
  using portal::pal_shell::Engine;
  using portal::pal_shell::Event;
  Engine engine(1);
  Event event;
  std::latch done{1};
  engine.bind([&](const Event& value) {
    if(value.request == 1) {
      event = value;
      done.count_down();
    }
  });
  engine.run(1, "/bin/sh", "printf size-fixture", "", false, 5000, 0, 4096);
  done.wait();
  CHECK(faults == 1 && event.status == "exited" && event.has_returncode && event.returncode == 0);
  CHECK(!event.stdout_total && event.stderr_total == 0 && !event.inline_output);
  CHECK(event.observation_error.starts_with("stdout size observation: ") && event.error.empty());
  int fd = open(event.stdout_path.c_str(), O_RDONLY | O_CLOEXEC);
  CHECK(fd >= 0);
  char bytes[32]{};
  CHECK(pread(fd, bytes, fixture.size(), 0) == static_cast<ssize_t>(fixture.size()));
  CHECK(std::string_view(bytes, fixture.size()) == fixture && close(fd) == 0);
  engine.close();
  CHECK(engine.callback_errors() == 0);
}
