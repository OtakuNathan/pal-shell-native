#pragma once
#include <cstdint>
#include <string_view>
namespace pal::shell::domain {
// Ordinary existing local request refusals. No operation or authorization
// policy is added here; this only preserves the compatibility diagnostics.
enum class LocalStateRejection : std::uint8_t {
  process_exited,
  stdin_closed,
  input_buffer_full,
  no_live_pty,
  pty_unsupported,
  resize_failed,
  session_running,
  output_writing,
  invalid_write_lease,
  result_capacity,
  identity_exhausted
};
[[nodiscard]] constexpr std::string_view rejection_diagnostic(LocalStateRejection failure) noexcept {
  switch(failure) {
  case LocalStateRejection::process_exited:
    return "session_not_running: process has exited";
  case LocalStateRejection::stdin_closed:
    return "stdin_closed: no writable PTY";
  case LocalStateRejection::input_buffer_full:
    return "input buffer full";
  case LocalStateRejection::no_live_pty:
    return "no live PTY";
  case LocalStateRejection::pty_unsupported:
    return "pty_unsupported: Windows prototype has no ConPTY";
  case LocalStateRejection::resize_failed:
    return "resize failed";
  case LocalStateRejection::session_running:
    return "session still running; terminate first";
  case LocalStateRejection::output_writing:
    return "output is still being written";
  case LocalStateRejection::invalid_write_lease:
    return "invalid write lease";
  case LocalStateRejection::identity_exhausted:
    return "local engine ID range exhausted";
  case LocalStateRejection::result_capacity:
    return "result_capacity: wait for running sessions or acknowledge/release completed results";
  }
  return "unrecognized local request rejection";
}
}
