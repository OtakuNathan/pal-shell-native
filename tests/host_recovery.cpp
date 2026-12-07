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
  {
    Service polls(1);
    CHECK(polls.start_poll("").code == 1);
    auto poll = polls.start_poll("[1,epoch]");
    CHECK(poll.code == 0 && polls.start_poll("[1,epoch]").ticket == poll.ticket);
    for(unsigned cycle = 1; cycle <= 12; ++cycle) {
      auto accepted = polls.claim(poll.ticket);
      CHECK(!accepted.code && accepted.attempt == cycle && polls.current(poll.ticket, cycle) == 0);
      CHECK(polls.current(poll.ticket, cycle + 1) == 7);
      CHECK(polls.feedback(poll.ticket, cycle, cycle % 2) == 0);
      CHECK(polls.inspect(poll.ticket).stage == Stage::waiting && polls.current(poll.ticket, cycle) == 7);
      CHECK(polls.feedback(poll.ticket, cycle, 0) == 8);
      if(cycle == 1) {
        uv_sleep(2);
        CHECK(polls.drive() == 0 && polls.inspect(poll.ticket).stage == Stage::offered);
      } else CHECK(polls.wake(poll.ticket) == 0);
    }
    CHECK(polls.claim(poll.ticket).attempt == 13);
    CHECK(polls.cancel_scope("[1,epoch]") == 0 && polls.current(poll.ticket, 13) == 7);
    CHECK(polls.inspect(poll.ticket).stage == Stage::draining && polls.retire(poll.ticket) == 7);
    auto reconnect = polls.start_poll("[1,epoch]");
    CHECK(reconnect.ticket != poll.ticket && polls.inspect(reconnect.ticket).stage == Stage::queued);
    CHECK(polls.feedback(poll.ticket, 13, 0) == 0);
    CHECK(settle(polls, poll.ticket).outcome == Outcome::cancelled);
    CHECK(polls.inspect(reconnect.ticket).stage == Stage::queued);
    CHECK(polls.retire(poll.ticket) == 0 && polls.claim(reconnect.ticket).attempt == 1);
    CHECK(polls.feedback(reconnect.ticket, 1, 2) == 0);
    CHECK(settle(polls, reconnect.ticket).outcome == Outcome::permanent);
    CHECK(polls.retire(reconnect.ticket) == 0 && polls.pending() == 0);
  }
  Service bounded(1);
  {
    Service slow(100);
    auto poll = slow.start_poll("slow-host-return");
    CHECK(slow.claim(poll.ticket).attempt == 1);
    uv_sleep(150); // No native drive while the accepted host callback awaits.
    const auto returned = uv_hrtime();
    CHECK(slow.feedback(poll.ticket, 1, 0) == 0 && slow.drive() == 0);
    CHECK(slow.inspect(poll.ticket).stage == Stage::waiting || uv_hrtime() - returned >= 90000000ULL);
    CHECK(slow.cancel_scope("slow-host-return") == 0 && settle(slow, poll.ticket).outcome == Outcome::cancelled);
    CHECK(slow.retire(poll.ticket) == 0);
  }
  std::array<Id, 256> tickets{};
  for(auto& ticket : tickets) {
    auto offered = bounded.start("", "independent read", false);
    CHECK(offered.code == 0);
    ticket = offered.ticket;
  }
  CHECK(bounded.start("", "capacity", false).code == 5);
  CHECK(bounded.start_poll("periodic-capacity").code == 5);
  CHECK(bounded.abandon(tickets[0]) == 0);
  CHECK(bounded.start("", "recovered capacity", false).code == 0);
  CHECK(bounded.close() == 0 && bounded.pending() == 0);
  Service readiness(1);
  auto parked = readiness.park(false);
  CHECK(parked.code == 0 && readiness.inspect(parked.ticket).stage == Stage::parked && readiness.active() == 0);
  CHECK(readiness.claim(parked.ticket).code == 7 && readiness.signal(false) == 0);
  CHECK(readiness.inspect(parked.ticket).stage == Stage::parked);
  CHECK(readiness.signal(true) == 0 && readiness.signal(true) == 0);
  CHECK(settle(readiness, parked.ticket).attempt == 0 && readiness.retire(parked.ticket) == 0);
  auto already_ready = readiness.park(true);
  CHECK(settle(readiness, already_ready.ticket).outcome == Outcome::success);
  auto single = readiness.start("", "refresh", false, 1, "scope:7");
  CHECK(readiness.claim(single.ticket).code == 0 && readiness.feedback(single.ticket, 1, 1) == 0);
  CHECK(settle(readiness, single.ticket).attempt == 1 && readiness.retire(single.ticket) == 0);
  auto one = readiness.start("", "one", false, 5, "scope:7"), other = readiness.start("", "other", false, 5, "scope:8");
  CHECK(readiness.claim(one.ticket).code == 0 && readiness.claim(other.ticket).code == 0);
  CHECK(readiness.cancel_scope("scope:7") == 0);
  CHECK(readiness.inspect(one.ticket).stage == Stage::draining && readiness.inspect(other.ticket).stage == Stage::in_flight);
  CHECK(readiness.feedback(one.ticket, 1, 0) == 0 && readiness.feedback(other.ticket, 1, 0) == 0);
  CHECK(settle(readiness, one.ticket).outcome == Outcome::cancelled && settle(readiness, other.ticket).outcome == Outcome::success);
  CHECK(readiness.retire(one.ticket) == 0 && readiness.retire(other.ticket) == 0 && readiness.active() == 0);
  CHECK(readiness.close() == 0 && readiness.pending() == 0);
  Service separate(1);
  for(unsigned i = 0; i < 256; ++i) CHECK(separate.park(false).code == 0);
  CHECK(separate.park(false).code == 5 && separate.active() == 0);
  auto acknowledgement = separate.start("output", "ack", true);
  CHECK(acknowledgement.code == 0 && separate.active() == 1);
  CHECK(separate.close() == 0 && separate.pending() == 0);
}
