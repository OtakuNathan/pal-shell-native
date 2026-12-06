#pragma once
#include "native/contract/identity.hpp"
#include <variant>
#include <string_view>
#include <array>

namespace pal::shell::contract {

// Independently report submission, process and delivery facts. A failed
// transfer is not evidence that an already admitted operation did not run.
enum class Extent : std::uint8_t { not_started, not_applied, applied, unknown };
enum class ProcessState : std::uint8_t { running, terminating, exited, cancelled, timed_out, failed };
enum class DeliveryState : std::uint8_t { pending, committed, failed };
// These names are the existing compatibility projection; business data
// remains ProcessState. One table drives both directions.
inline constexpr std::array process_state_names{
    std::pair{ProcessState::running, std::string_view{"running"}},     std::pair{ProcessState::terminating, std::string_view{"terminating"}},
    std::pair{ProcessState::exited, std::string_view{"exited"}},       std::pair{ProcessState::cancelled, std::string_view{"cancelled"}},
    std::pair{ProcessState::timed_out, std::string_view{"timed_out"}}, std::pair{ProcessState::failed, std::string_view{"failed"}},
};
[[nodiscard]] constexpr std::string_view process_state_name(ProcessState value) noexcept {
  for(auto name : process_state_names)
    if(name.first == value) return name.second;
  return {};
}
[[nodiscard]] constexpr std::optional<ProcessState> parse_process_status(std::string_view value) noexcept {
  for(auto name : process_state_names)
    if(name.second == value) return name.first;
  return std::nullopt;
}

// Ordinary control receipts are distinct from process state.
enum class ControlStatus : std::uint8_t {
  rejected,
  input_accepted,
  released,
  output_released,
  acknowledged,
  wait_cancelled,
  cancel_requested,
  write_acquired,
  write_released,
  output_read
};
inline constexpr std::array control_status_names{
    std::pair{ControlStatus::rejected, std::string_view{"rejected"}},
    std::pair{ControlStatus::input_accepted, std::string_view{"input_accepted"}},
    std::pair{ControlStatus::released, std::string_view{"released"}},
    std::pair{ControlStatus::output_released, std::string_view{"output_released"}},
    std::pair{ControlStatus::output_read, std::string_view{"output_read"}},
    std::pair{ControlStatus::acknowledged, std::string_view{"acknowledged"}},
    std::pair{ControlStatus::wait_cancelled, std::string_view{"wait_cancelled"}},
    std::pair{ControlStatus::cancel_requested, std::string_view{"cancel_requested"}},
    std::pair{ControlStatus::write_acquired, std::string_view{"write_acquired"}},
    std::pair{ControlStatus::write_released, std::string_view{"write_released"}},
};
[[nodiscard]] constexpr std::string_view control_status_name(ControlStatus value) noexcept {
  for(auto name : control_status_names)
    if(name.first == value) return name.second;
  return {};
}
[[nodiscard]] constexpr std::optional<ControlStatus> parse_control_status(std::string_view value) noexcept {
  for(auto name : control_status_names)
    if(name.second == value) return name.first;
  return std::nullopt;
}

struct Failure {
  Extent extent;
  std::string code;
  std::string diagnostic;
};
struct OutputCoverage {
  ByteCursor stdout_bytes;
  ByteCursor stderr_bytes;
};
struct Snapshot {
  SessionId session;
  EventSequence sequence;
  WatchGeneration watch;
  ProcessState state;
  OutputCoverage captured;
  std::optional<std::int32_t> exit_status;
};
struct DeliveryReceipt {
  DeliveryRevision revision;
  EventSequence event;
  OutputCoverage coverage;
  DeliveryState state;
};
using Observation = std::variant<Snapshot, Failure>;

constexpr bool terminal(ProcessState s) noexcept {
  return s == ProcessState::exited || s == ProcessState::cancelled || s == ProcessState::timed_out || s == ProcessState::failed;
}

// These facts come from verified owner identity and the retained result
// ledger, not peer-supplied flags. This is a pure policy check.
struct AdoptionFacts {
  bool owned;
  bool consumed;
  bool same_epoch;
};
constexpr bool may_adopt(AdoptionFacts facts) noexcept { return facts.owned && !facts.consumed && facts.same_epoch; }
struct RegressionFacts {
  bool older_watch;
  bool older_sequence;
  bool terminal_regression;
  bool lost_bytes;
};
constexpr bool is_regression(RegressionFacts facts) noexcept {
  return facts.older_watch || facts.older_sequence || facts.terminal_regression || facts.lost_bytes;
}

// Only compare snapshots already proven to belong to the same owner identity.
constexpr bool nonregressing(Snapshot before, Snapshot after) noexcept {
  return before.session == after.session &&
         !is_regression({after.watch < before.watch, after.sequence < before.sequence, terminal(before.state) && !terminal(after.state),
                         after.captured.stdout_bytes < before.captured.stdout_bytes || after.captured.stderr_bytes < before.captured.stderr_bytes});
}
} // namespace pal::shell::contract
