#include "input_file.h"
#include "runtime.h"
#include <atomic>
#include <dirent.h>
#include <latch>
#include <cstdlib>
using namespace portal::pal_shell;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
static std::atomic<bool> fail_write{false};
extern "C" size_t __real_fwrite(const void*, size_t, size_t, FILE*);
extern "C" size_t __wrap_fwrite(const void* bytes, size_t size, size_t count, FILE* stream) {
  if(fail_write.load()) { errno = ENOSPC; return 0; }
  return __real_fwrite(bytes, size, count, stream);
}
static int descriptors() {
  auto dir = opendir("/dev/fd"); CHECK(dir);
  int count = 0;
  while(readdir(dir)) ++count;
  closedir(dir); return count;
}
int main() {
  const int before = descriptors();
  for(const auto& bytes : {std::string{}, std::string("a\0b", 3), std::string(200000, 'x')}) {
    auto result = InputFile::create(bytes);
    auto& owner = std::get<std::unique_ptr<InputFile>>(result);
    CHECK(fcntl(owner->fd(), F_GETFD) & FD_CLOEXEC);
    std::string actual(bytes.size(), '\0');
    CHECK(read(owner->fd(), actual.data(), actual.size()) == static_cast<ssize_t>(bytes.size()));
    CHECK(actual == bytes);
  }
  fail_write = true;
  for(int i = 0; i < 20; ++i) {
    auto result = InputFile::create("payload");
    auto failure = std::get_if<InputCreateFailure>(&result);
    CHECK(failure && failure->stage == InputCreateStage::write && failure->error == ENOSPC);
    CHECK(descriptors() == before);
  }
  char marker[] = "/tmp/pal-input-create-XXXXXX";
  int fd = mkstemp(marker); CHECK(fd >= 0); close(fd); unlink(marker);
  Engine engine(1, 0, 0, "/tmp");
  Event received;
  std::latch done{1};
  engine.bind([&](const Event& event) {
    if(event.request == 1) { received = event; done.count_down(); }
  });
  engine.run_with_stdin(1, "/bin/sh", std::string("touch ") + marker, "", false, 5000, 0, 4096, "payload");
  done.wait();
  CHECK(received.status == "failed" && !received.has_returncode);
  CHECK(received.error.starts_with("stdin write: "));
  CHECK(access(marker, F_OK) != 0 && errno == ENOENT);
  engine.close();
  fail_write = false;
}
