// The actual generated Engine bridge compiled with exceptions disabled.
#include "native/domain/engine_clock.hpp"
#include <cstdlib>
using portal::pal_shell::ClockCode;
using portal::pal_shell::EngineClock;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main() {
  EngineClock clock;
  CHECK(clock.start(100, 50).applied());
  auto before = clock.view();
  auto invalid = clock.watch(101, 0, 0);
  CHECK(invalid.code() == ClockCode::invalid_wait && !invalid.applied());
  CHECK(invalid.diagnostic() == "invalid_wait: use 1..300000 milliseconds");
  CHECK(clock.view().deadline == before.deadline && clock.view().generation == before.generation);
  auto expired = clock.extend(150, 5);
  CHECK(expired.code() == ClockCode::not_running && !expired.applied());
  CHECK(clock.view().deadline == before.deadline);
  CHECK(clock.stop().applied() && clock.stop().applied());
  CHECK(clock.unwatch().applied() && !clock.view().watching);
  EngineClock unlimited;
  CHECK(unlimited.start(100, 0).applied());
  CHECK(unlimited.extend(101, 5).code() == ClockCode::no_deadline);
}
