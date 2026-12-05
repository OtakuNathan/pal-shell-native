// Passive descriptor metadata receipt fixture. No process or network I/O.
#include "native/io/output_size.hpp"
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

using pal::shell::contract::ByteCursor;
using pal::shell::io::OutputSizeFailure;
using pal::shell::io::size_output;
namespace {
enum class Fault { none, interrupt_once, error, negative };
int target = -1;
Fault fault = Fault::none;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "size output fixture line %d: %s\n", __LINE__, #x);                                                                                 \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
}
extern "C" int __real_fstat(int, struct stat*);
extern "C" int __wrap_fstat(int fd, struct stat* status) {
  if(fd != target) return __real_fstat(fd, status);
  if(fault == Fault::interrupt_once) {
    fault = Fault::none;
    errno = EINTR;
    return -1;
  }
  if(fault == Fault::error) {
    errno = EIO;
    return -1;
  }
  auto result = __real_fstat(fd, status);
  if(!result && fault == Fault::negative) status->st_size = -1;
  return result;
}
int main() {
  char name[] = "/tmp/pal-size-output-fixture-XXXXXX";
  int fd = mkstemp(name);
  CHECK(fd >= 0 && unlink(name) == 0);
  target = fd;
  auto empty = size_output(fd);
  CHECK(std::holds_alternative<ByteCursor>(empty) && std::get<ByteCursor>(empty).value() == 0);
  CHECK(write(fd, "fixture", 7) == 7);
  fault = Fault::interrupt_once;
  auto known = size_output(fd);
  CHECK(fault == Fault::none && std::holds_alternative<ByteCursor>(known) && std::get<ByteCursor>(known).value() == 7);
  fault = Fault::error;
  auto unknown = size_output(fd);
  CHECK(std::holds_alternative<OutputSizeFailure>(unknown) && std::get<OutputSizeFailure>(unknown).error == EIO);
  fault = Fault::negative;
  auto corrupt = size_output(fd);
  CHECK(std::holds_alternative<OutputSizeFailure>(corrupt) && std::get<OutputSizeFailure>(corrupt).error == EOVERFLOW);
  fault = Fault::none;
  CHECK(std::get<ByteCursor>(size_output(fd)).value() == 7);
  CHECK(close(fd) == 0);
}
