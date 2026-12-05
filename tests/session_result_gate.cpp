#include "native/domain/session_result_gate.hpp"
#include <cstdlib>
using pal::shell::domain::SessionResultGate;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main() {
  using State = SessionResultGate::State;
  SessionResultGate ordinary;
  CHECK(!ordinary.exit_seen() && !ordinary.settled() && !ordinary.flow_done() && !ordinary.finished());
  CHECK(!ordinary.publish());
  CHECK(!ordinary.settled_after_reap(true, true));
  CHECK(ordinary.observed_exit());
  CHECK(ordinary.exit_seen() && !ordinary.settled());
  CHECK(!ordinary.settled_after_reap(true, false));
  CHECK(!ordinary.settled_after_reap(false, true));
  CHECK(ordinary.settled_after_reap(true, true));
  CHECK(ordinary.state() == State::ProcessSettled && !ordinary.publish());
  CHECK(ordinary.flow_completed());
  CHECK(ordinary.publish());
  CHECK(ordinary.finished() && ordinary.settled() && ordinary.exit_seen() && ordinary.flow_done());
  CHECK(!ordinary.publish());
  SessionResultGate early_flow;
  CHECK(early_flow.flow_completed());
  CHECK(early_flow.observed_exit());
  CHECK(!early_flow.publish());
  CHECK(early_flow.settled_after_reap(true, true));
  CHECK(early_flow.publish());
  SessionResultGate spawn_failure;
  CHECK(spawn_failure.settled_spawn_failure());
  CHECK(!spawn_failure.publish());
  CHECK(spawn_failure.flow_completed());
  CHECK(spawn_failure.publish());
  CHECK(spawn_failure.finished() && spawn_failure.settled() && spawn_failure.flow_done() && !spawn_failure.exit_seen());
  SessionResultGate failed_after_flow;
  CHECK(failed_after_flow.flow_completed());
  CHECK(failed_after_flow.settled_spawn_failure());
  CHECK(failed_after_flow.publish());
  SessionResultGate exited;
  CHECK(exited.observed_exit());
  CHECK(!exited.settled_spawn_failure());
  CHECK(exited.flow_completed());
  CHECK(exited.settled_after_reap(true, true));
  CHECK(exited.publish());
}
