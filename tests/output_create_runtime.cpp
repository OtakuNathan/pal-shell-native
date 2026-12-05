// Linux-only fixture for private output ownership. The only child request
// is a benign printf whose pre-start directory acquisition must fail.
#include "output_files.h"
#include "runtime.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <latch>
#include <string_view>

using portal::pal_shell::OutputFiles;
using pal::shell::io::OutputCreateFailure;
using pal::shell::io::OutputCreateStage;
namespace {
enum class Fault { none, stderr_denied, stderr_conflict };
Fault fault = Fault::none;
std::filesystem::path conflict_path;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "output create fixture line %d: %s\n", __LINE__, #x);                                                                               \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
}
extern "C" int __real_open(const char*, int, ...);
extern "C" int __wrap_open(const char* path, int flags, ...) {
  int mode = 0;
  if(flags & O_CREAT) {
    va_list args;
    va_start(args, flags);
    mode = va_arg(args, int);
    va_end(args);
  }
  if(fault != Fault::none && (flags & O_EXCL) && std::string_view(path).ends_with("/stderr") &&
     std::string_view(path).find("/pal-native-shell-output-") != std::string_view::npos) {
    if(fault == Fault::stderr_denied) {
      errno = EACCES;
      return -1;
    }
    // Simulates a foreign entry at the failed O_EXCL path. The factory
    // has not acquired it and must leave it intact.
    int fd = __real_open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && ::write(fd, "foreign", 7) == 7 && close(fd) == 0);
    conflict_path = path;
    errno = EEXIST;
    return -1;
  }
  return flags & O_CREAT ? __real_open(path, flags, mode) : __real_open(path, flags);
}
int main() {
  char name[] = "/tmp/pal-output-create-fixture-XXXXXX";
  CHECK(mkdtemp(name));
  const std::filesystem::path base{name};
  CHECK(std::filesystem::is_empty(base));
  auto missing = OutputFiles::create((base / "missing").string(), false);
  CHECK(std::holds_alternative<OutputCreateFailure>(missing));
  auto failed = std::get<OutputCreateFailure>(missing);
  CHECK(failed.stage == OutputCreateStage::directory && failed.error.value() == ENOENT);
  CHECK(std::filesystem::is_empty(base));

  {
    auto result = OutputFiles::create(base.string(), false);
    CHECK(std::holds_alternative<std::unique_ptr<OutputFiles>>(result));
    auto owner = std::get<std::unique_ptr<OutputFiles>>(std::move(result));
    CHECK(owner->out >= 0 && owner->err >= 0);
    CHECK(std::filesystem::is_regular_file(owner->stdout_path) && std::filesystem::is_regular_file(owner->stderr_path));
  }
  CHECK(std::filesystem::is_empty(base));

  fault = Fault::stderr_denied;
  auto denied = OutputFiles::create(base.string(), false);
  CHECK(std::holds_alternative<OutputCreateFailure>(denied));
  failed = std::get<OutputCreateFailure>(denied);
  CHECK(failed.stage == OutputCreateStage::stderr_file && failed.error.value() == EACCES);
  CHECK(std::filesystem::is_empty(base));

  fault = Fault::stderr_conflict;
  auto conflict = OutputFiles::create(base.string(), false);
  fault = Fault::none;
  CHECK(std::holds_alternative<OutputCreateFailure>(conflict));
  failed = std::get<OutputCreateFailure>(conflict);
  CHECK(failed.stage == OutputCreateStage::stderr_file && failed.error.value() == EEXIST);
  CHECK(std::filesystem::is_regular_file(conflict_path));
  CHECK(!std::filesystem::exists(conflict_path.parent_path() / "stdout"));
  int fd = open(conflict_path.c_str(), O_RDONLY | O_CLOEXEC);
  CHECK(fd >= 0);
  char bytes[7]{};
  CHECK(::read(fd, bytes, sizeof(bytes)) == 7 && std::string_view(bytes, 7) == "foreign" && close(fd) == 0);
  CHECK(std::filesystem::remove(conflict_path) && std::filesystem::remove(conflict_path.parent_path()));
  CHECK(std::filesystem::is_empty(base));

  {
    portal::pal_shell::Engine engine(1, 0, 0, (base / "missing").string());
    portal::pal_shell::Event received;
    std::latch done{1};
    engine.bind([&](const portal::pal_shell::Event& event) {
      if(event.request == 1) {
        received = event;
        done.count_down();
      }
    });
    engine.run(1, "/bin/sh", "printf should-not-run", "", false, 5000, 0, 4096);
    done.wait();
    CHECK(received.status == "failed" && !received.has_returncode);
    CHECK(received.error.starts_with("output directory: "));
    CHECK(received.stdout_path.empty() && received.stderr_path.empty() && received.stdout_total == 0 && received.stderr_total == 0);
    engine.close();
    CHECK(engine.callback_errors() == 0);
  }
  CHECK(std::filesystem::is_empty(base) && std::filesystem::remove(base));
}
