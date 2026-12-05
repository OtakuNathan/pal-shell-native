#include "native/io/posix_wait_status.hpp"
#include <cstdlib>
#include <signal.h>
using namespace pal::shell::io;
using pal::shell::domain::ExitStatus;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main() {
  CHECK((decode_exit_status(RawWaitStatus{0}) == ExitStatus{0, 0}));
  CHECK((decode_exit_status(RawWaitStatus{7 << 8}) == ExitStatus{7, 0}));
  CHECK((decode_exit_status(RawWaitStatus{SIGTERM}) == ExitStatus{-SIGTERM, SIGTERM}));
  CHECK(!decode_exit_status(RawWaitStatus{(SIGSTOP << 8) | 0x7f}));
}
