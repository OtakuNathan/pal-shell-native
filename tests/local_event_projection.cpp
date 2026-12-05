// The actual output projector; no worker command dispatch.
#include "native/contract/local_event_projection.hpp"
#include <cstdlib>
#include <limits>

using portal::pal_shell::Event;
using namespace pal::shell::contract;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main() {
  Event event;
  event.status = "running";
  event.request = 2;
  event.session = 10;
  event.output = 10;
  event.stdout_total = 5;
  event.stderr_total = 13;
  event.has_deadline = true;
  event.elapsed_ms = 10;
  event.remaining_ms = 20;
  auto result = project_local_event(event);
  CHECK(std::holds_alternative<LocalEvent>(result));
  auto frame = std::get<LocalEvent>(std::move(result));
  CHECK(frame.status == "running" && frame.session == 10 && frame.stdout_total == 5 && frame.stderr_total == 13);
  w::bytes bytes;
  CHECK(w::encode_into<w::record<LocalEvent>>(frame, bytes) == w::errc::ok);
  CHECK(w::decode<w::record<LocalEvent>>(w::view(bytes)));
  event.stdout_total.reset();
  CHECK(std::get<LocalEventProjectionFailure>(project_local_event(event)) == LocalEventProjectionFailure::unknown_metadata);
  event.stdout_total = 0;
  event.observation_error = "unconfirmed observation";
  CHECK(std::get<LocalEventProjectionFailure>(project_local_event(event)) == LocalEventProjectionFailure::unknown_metadata);
  event.observation_error.clear();
  event.session = 0;
  CHECK(std::get<LocalEventProjectionFailure>(project_local_event(event)) == LocalEventProjectionFailure::invalid_identity);
  event.session = 10;
  event.has_returncode = true;
  CHECK(std::get<LocalEventProjectionFailure>(project_local_event(event)) == LocalEventProjectionFailure::invalid_exit_status);
  event.has_returncode = false;
  event.elapsed_ms = std::numeric_limits<std::uint64_t>::max();
  CHECK(std::get<LocalEventProjectionFailure>(project_local_event(event)) == LocalEventProjectionFailure::clock_overflow);
  event.status = "exited";
  event.session = 0;
  event.has_returncode = true;
  event.returncode = 7;
  // Terminal deadline is intentionally hidden in the semantic contract.
  CHECK(std::holds_alternative<LocalEvent>(project_local_event(event)));
  event.status = "failed";
  event.has_returncode = false;
  event.error = "reap child: status unavailable";
  auto failed = std::get<LocalEvent>(project_local_event(event));
  CHECK(failed.status == "failed" && !failed.has_returncode && failed.error == event.error);
  bytes.clear();
  CHECK(w::encode_into<w::record<LocalEvent>>(failed, bytes) == w::errc::ok);
  auto decoded = w::decode<w::record<LocalEvent>>(w::view(bytes));
  CHECK(decoded && !decoded.value.has_returncode);
  for(auto status : control_status_names) {
    Event receipt;
    receipt.status = control_status_name(status.first);
    CHECK(parse_control_status(status.second) == status.first);
    CHECK(std::holds_alternative<LocalEvent>(project_local_event(receipt)));
  }
  event.status = "invented";
  CHECK(std::get<LocalEventProjectionFailure>(project_local_event(event)) == LocalEventProjectionFailure::invalid_status);
}
