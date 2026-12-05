// Passive byte-budget and owned-descriptor fault fixture.
#include "native/domain/output_capture.hpp"
#include "native/io/output_write.hpp"
#include <cstdio>
#include <cstdlib>
#include <limits>
#ifndef _WIN32
#include <fcntl.h>
#include <vector>
#endif

using pal::shell::domain::OutputCaptureBudget;
using pal::shell::io::append_output;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "capture fixture line %d: %s\n", __LINE__, #x);                                                                                     \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)

constexpr bool check_budget() {
  OutputCaptureBudget budget(8);
  auto a = budget.plan(6);
  if(a.writable != 6 || !budget.commit(a, 3) || budget.retained().value() != 3) return false;
  if(budget.commit(a, 1)) return false; // stale cursor
  auto b = budget.plan(9);
  if(b.writable != 5 || budget.commit(b, 6)) return false;
  auto forged = b;
  forged.writable = 9;
  if(budget.commit(forged, 1)) return false;
  if(!budget.commit(b, 5) || budget.retained().value() != 8) return false;
  auto exhausted = budget.plan(1);
  if(exhausted.writable != 0 || !budget.commit(exhausted, 0)) return false;
  OutputCaptureBudget unlimited;
  auto huge = unlimited.plan(std::numeric_limits<std::uint64_t>::max());
  return !unlimited.limited() && unlimited.commit(huge, huge.writable) && unlimited.plan(1).writable == 0;
}
static_assert(check_budget());

int main() {
  CHECK(check_budget());
#ifndef _WIN32
  char unused = 'x';
  auto failed = append_output(-1, std::span<const char>(&unused, 1));
  CHECK(!failed.complete() && failed.written == 0 && failed.error == EBADF);
  CHECK(append_output(-1, {}).complete());

  int descriptors[2];
  CHECK(::pipe(descriptors) == 0);
  auto flags = fcntl(descriptors[1], F_GETFL);
  CHECK(flags >= 0 && fcntl(descriptors[1], F_SETFL, flags | O_NONBLOCK) == 0);
  // A stalled local pipe yields an actual short successful write followed by
  // EAGAIN. The receipt must not count the unretained suffix.
  std::size_t amount = 4 * 1024 * 1024;
#ifdef F_GETPIPE_SZ
  const int capacity = fcntl(descriptors[1], F_GETPIPE_SZ);
  CHECK(capacity > 0);
  amount = static_cast<std::size_t>(capacity) + 8192;
#endif
  std::vector<char> bytes(amount, 'q');
  OutputCaptureBudget budget(amount);
  auto allowance = budget.plan(amount);
  auto receipt = append_output(descriptors[1], bytes);
  CHECK(!receipt.complete() && receipt.written > 0 && receipt.written < amount);
  CHECK(receipt.error == EAGAIN || receipt.error == EWOULDBLOCK);
  CHECK(budget.commit(allowance, receipt.written) && budget.retained().value() == receipt.written);
  CHECK(::close(descriptors[1]) == 0);
  std::size_t read = 0;
  char buffer[4096];
  for(;;) {
    auto n = ::read(descriptors[0], buffer, sizeof(buffer));
    if(n == 0) break;
    CHECK(n > 0);
    for(int i = 0; i < n; ++i) CHECK(buffer[i] == 'q');
    read += static_cast<std::size_t>(n);
  }
  CHECK(::close(descriptors[0]) == 0 && read == receipt.written);
#endif
}
