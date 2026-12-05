#include "native/contract/local_observation_adapter.hpp"
#include <cstdlib>
using namespace pal::shell::contract;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main() {
  auto epoch = WorkerEpoch::parse("fixture-epoch");
  CHECK(epoch);
  LocalEvent event;
  event.request = 2;
  event.session = 10;
  event.output = 11;
  event.status = "running";
  event.watching = true;
  event.has_deadline = true;
  event.elapsed_ms = 10;
  event.remaining_ms = 20;
  event.stdout_total = 5;
  event.stderr_total = 13;
  event.event_sequence = 4;
  event.watch_generation = 2;
  w::bytes frame;
  CHECK(w::encode_into<w::record<LocalEvent>>(event, frame) == w::errc::ok);
  auto roundtrip = w::decode<w::record<LocalEvent>>(w::view(frame));
  CHECK(roundtrip);
  auto projected = project_local_observation(*epoch, std::move(roundtrip.value));
  auto* result = std::get_if<PassiveSnapshot>(&projected);
  CHECK(result && result->session == SessionId{10} && std::get<LocalOutputId>(result->output) == LocalOutputId{11});
  CHECK(result->captured.stdout_bytes == ByteCursor{5} && result->captured.stderr_bytes == ByteCursor{13});
  CHECK(result->semantic.deadline.elapsed_deadline == Duration{30});
  event.session = 0;
  CHECK(std::get<SnapshotDecodeCode>(project_local_observation(*epoch, event)) == SnapshotDecodeCode::invalid_identity);
  event.status = "exited";
  event.has_returncode = true;
  event.returncode = 7;
  projected = project_local_observation(*epoch, event);
  result = std::get_if<PassiveSnapshot>(&projected);
  CHECK(result && !result->session && result->semantic.returncode == 7);
  event.status = "failed";
  event.output = 0;
  event.has_returncode = false;
  projected = project_local_observation(*epoch, event);
  CHECK(std::holds_alternative<PassiveSnapshot>(projected)); // pre-spawn failure
  event.status = "acknowledged";
  CHECK(std::get<SnapshotDecodeCode>(project_local_observation(*epoch, event)) == SnapshotDecodeCode::invalid_status);
}
