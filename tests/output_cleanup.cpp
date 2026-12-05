#include "native/domain/output_cleanup.hpp"
#include <cstdlib>
using pal::shell::domain::OutputCleanup;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main() {
  using State = OutputCleanup::State;
  using Attempt = OutputCleanup::Attempt;
  OutputCleanup invalid(0);
  CHECK(!invalid.commit(true));
  OutputCleanup failed(2);
  CHECK(!failed.record(Attempt::confirmed));
  CHECK(failed.commit(false));
  CHECK(!failed.covered());
  CHECK(!failed.commit(true));
  CHECK(failed.record(Attempt::retryable));
  CHECK(failed.state() == State::Pending && failed.attempts() == 1);
  CHECK(failed.record(Attempt::retryable));
  CHECK(failed.state() == State::Exhausted && failed.attempts() == 2);
  CHECK(!failed.record(Attempt::confirmed));
  CHECK(!failed.covered());
  OutputCleanup good(1);
  CHECK(good.commit(true));
  CHECK(good.covered() && good.record(Attempt::confirmed));
  CHECK(good.state() == State::Released);
  CHECK(!good.close());
  OutputCleanup closed(2);
  CHECK(closed.commit(true) && closed.close());
  CHECK(closed.state() == State::Closed && closed.covered() && closed.attempts() == 0);
}
