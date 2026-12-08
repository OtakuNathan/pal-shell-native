#pragma once
#include "native/contract/legacy_observation.hpp"
#include "runtime.h"
#include "local_wire_generated.h"
#include <lease/lease.hpp>
#include <array>
#include <string_view>

namespace pal::shell::contract {
enum class LocalEventProjectionFailure : std::uint8_t { unknown_metadata, invalid_status, invalid_identity, invalid_exit_status, clock_overflow };
using LocalEventProjection = std::variant<LocalEvent, LocalEventProjectionFailure>;

[[nodiscard]] inline LocalEventProjection project_local_event(lease::access::shared_access<portal::pal_shell::Event const> source) {
  return source.read([](portal::pal_shell::Event const& event) -> LocalEventProjection {
    // v3-compatible local wire cannot express unknown sizes or independent
    // observation errors. Refuse before constructing any wire record.
    if(!event.stdout_total || !event.stderr_total || !event.observation_error.empty()) return LocalEventProjectionFailure::unknown_metadata;
    if(auto state = parse_process_status(event.status)) {
      if(auto error = validate_process_identity(SessionId{event.session}, false, *state, event.has_returncode)) {
        return *error == SnapshotDecodeCode::invalid_identity ? LocalEventProjectionFailure::invalid_identity
                                                              : LocalEventProjectionFailure::invalid_exit_status;
      }
      if(!domain::semantic_clock({event.has_deadline, !terminal(*state), Duration{event.elapsed_ms}, Duration{event.remaining_ms}}) ||
         !domain::semantic_clock({event.has_wake, true, Duration{event.elapsed_ms}, Duration{event.wake_remaining_ms}}))
        return LocalEventProjectionFailure::clock_overflow;
    } else if(!parse_control_status(event.status)) {
      return LocalEventProjectionFailure::invalid_status;
    }
    return LocalEvent{event.request,
                      event.session,
                      event.output,
                      event.event_kind,
                      event.event_sequence,
                      event.watch_generation,
                      event.elapsed_ms,
                      event.remaining_ms,
                      event.wake_remaining_ms,
                      event.watching,
                      event.has_deadline,
                      event.has_wake,
                      event.status,
                      event.error.substr(0, 8192),
                      event.stdout_path,
                      event.stderr_path,
                      *event.stdout_total,
                      *event.stderr_total,
                      event.returncode,
                      event.signal,
                      event.has_returncode,
                      event.tty,
                      event.truncated};
  });
}
}
