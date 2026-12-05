// Passive read receipt fixture for a file owned by this test.
#include "native/io/output_read.hpp"
#include <cstdio>
#include <cstdlib>
#include <limits>
#ifndef _WIN32
#include <fcntl.h>
#endif

using pal::shell::io::read_output;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "output read fixture line %d: %s\n", __LINE__, #x);                                                                                 \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
int main() {
  auto oversized = read_output(-1, std::numeric_limits<std::uint64_t>::max());
  CHECK(!oversized.complete() && oversized.error == EOVERFLOW && oversized.bytes.empty());
  CHECK(read_output(-1, 0).complete());
#ifndef _WIN32
  auto invalid = read_output(-1, 1);
  CHECK(!invalid.complete() && invalid.error == EBADF && invalid.bytes.empty());
  char path[] = "/tmp/pal-output-read-fixture-XXXXXX";
  int fd = mkstemp(path);
  CHECK(fd >= 0 && unlink(path) == 0);
  CHECK(::write(fd, "hello", 5) == 5);
  auto exact = read_output(fd, 5);
  CHECK(exact.complete() && exact.bytes == "hello" && lseek(fd, 0, SEEK_CUR) == 5);
  auto short_read = read_output(fd, 8);
  CHECK(!short_read.complete() && short_read.error == EIO && short_read.bytes == "hello");
  CHECK(lseek(fd, 0, SEEK_CUR) == 5 && close(fd) == 0);
#endif
}
