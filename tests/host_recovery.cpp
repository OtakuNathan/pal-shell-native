#include "native/service/host_recovery.hpp"
#include <cstdio>
using namespace pal::shell::service::host_recovery;
#define CHECK(value)                                                                                                                                           \
  do {                                                                                                                                                         \
    if(!(value)) {                                                                                                                                             \
      std::fprintf(stderr, "host recovery %d: %s\n", __LINE__, #value);                                                                                        \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
#error "Host recovery fixture requires disabled exceptions"
#endif
static Reply settle(Service& service, Id ticket) {
  for(unsigned i = 0; i < 8; ++i) {
    CHECK(service.drive() == 0);
    auto value = service.inspect(ticket);
    if(value.stage == Stage::joined) return value;
  }
  CHECK(false);
  return {};
}
int main() {
  Service service(1);
  CHECK(service.status() == 0);
  auto first = service.start("output:epoch:one", "event:1", true);
  CHECK(first.code == 0 && first.ticket);
  CHECK(service.start("output:epoch:one", "event:2", true).ticket == first.ticket);
  for(unsigned attempt = 1; attempt <= 5; ++attempt) {
    auto call = service.claim(first.ticket);
    CHECK(call.code == 0 && call.attempt == attempt);
    CHECK(service.claim(first.ticket).code == 7);
    CHECK(service.feedback(first.ticket, attempt + 1, 1) == 8);
    CHECK(service.feedback(first.ticket, attempt, 1) == 0);
    CHECK(service.feedback(first.ticket, attempt, 0) == 8);
    if(attempt < 5) {
      CHECK(service.inspect(first.ticket).stage == Stage::waiting);
      CHECK(service.wake(first.ticket) == 0);
    }
  }
  auto done = settle(service, first.ticket);
  CHECK(done.attempt == 5 && done.outcome == Outcome::retryable);
  CHECK(service.start("output:epoch:one", "event:3", true).ticket == first.ticket);
  CHECK(service.retire(first.ticket) == 0);
  auto live = service.start("session:7", "wait:1", false);
  auto next = service.start("session:7", "wait:2", false);
  CHECK(live.code == 0 && next.code == 0 && next.ticket != live.ticket);
  CHECK(service.inspect(next.ticket).stage == Stage::queued);
  CHECK(service.claim(live.ticket).code == 0);
  CHECK(service.cancel(live.ticket) == 0 && service.pending() == 2);
  CHECK(service.inspect(live.ticket).stage == Stage::draining);
  CHECK(service.retire(live.ticket) == 7);
  CHECK(service.feedback(live.ticket, 1, 0) == 0);
  CHECK(settle(service, live.ticket).outcome == Outcome::cancelled);
  CHECK(service.inspect(next.ticket).stage == Stage::queued);
  CHECK(service.retire(live.ticket) == 0);
  CHECK(service.claim(next.ticket).code == 0);
  CHECK(service.feedback(next.ticket, 1, 0) == 0);
  CHECK(settle(service, next.ticket).outcome == Outcome::success);
  auto cancelled = service.start("cancel", "one", true);
  CHECK(service.cancel(cancelled.ticket) == 0);
  CHECK(settle(service, cancelled.ticket).outcome == Outcome::cancelled);
  CHECK(service.pending() == 0 && service.close() == 0);
  CHECK(service.start("closed", "one", true).code == 9);
  Service bounded(1);
  std::array<Id, 256> tickets{};
  for(auto& ticket : tickets) {
    auto offered = bounded.start("", "independent read", false);
    CHECK(offered.code == 0);
    ticket = offered.ticket;
  }
  CHECK(bounded.start("", "capacity", false).code == 5);
  CHECK(bounded.abandon(tickets[0]) == 0);
  CHECK(bounded.start("", "recovered capacity", false).code == 0);
  CHECK(bounded.close() == 0 && bounded.pending() == 0);
}
