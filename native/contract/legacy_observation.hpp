#pragma once
#include "native/domain/observation_facts.hpp"

namespace pal::shell::contract {

using OutputIdentity = std::variant<std::monostate, LocalOutputId, OutputToken>;
enum class SnapshotDecodeCode : std::uint8_t { invalid_status, invalid_identity, invalid_exit_status, clock_overflow, invalid_legacy_field, stale_epoch };

struct PassiveSnapshot {
  WorkerEpoch epoch;
  std::optional<SessionId> session;
  OutputIdentity output;
  RequestId request;
  EventSequence sequence;
  WatchGeneration watch;
  ProcessState process;
  OutputCoverage captured;
  domain::SemanticObservation semantic;
};
using PassiveSnapshotResult = std::variant<PassiveSnapshot, SnapshotDecodeCode>;

// This record is supplied only after a legacy transport has decoded and
// admitted its existing message. It does not hold paths or executable input.
struct LegacySnapshotFields {
  WorkerEpoch epoch;
  std::uint64_t session;
  OutputIdentity output;
  std::uint64_t request;
  std::uint64_t sequence;
  std::uint64_t watch;
  std::string status;
  std::uint64_t stdout_bytes;
  std::uint64_t stderr_bytes;
  std::optional<std::int32_t> returncode;
  std::int32_t signal;
  bool watching;
  bool has_deadline;
  bool has_wake;
  bool truncated;
  std::uint64_t elapsed;
  std::uint64_t remaining;
  std::uint64_t wake_remaining;
  std::optional<std::string> error;
  std::optional<std::string> observation_error;
};

[[nodiscard]] inline std::optional<ProcessState> parse_process_status(std::string value) noexcept {
  if(value == "running") return ProcessState::running;
  if(value == "terminating") return ProcessState::terminating;
  if(value == "exited") return ProcessState::exited;
  if(value == "cancelled") return ProcessState::cancelled;
  if(value == "timed_out") return ProcessState::timed_out;
  if(value == "failed") return ProcessState::failed;
  return std::nullopt;
}

[[nodiscard]] inline PassiveSnapshotResult snapshot_from_legacy(LegacySnapshotFields value) noexcept {
  auto status = parse_process_status(std::move(value.status));
  if(!status) return SnapshotDecodeCode::invalid_status;
  const auto local = std::get_if<LocalOutputId>(&value.output);
  if((local && !local->present()) || (!value.session && !terminal(*status))) return SnapshotDecodeCode::invalid_identity;
  // A failed spawn has no output ID or public session. Keep its terminal
  // failure fact as a result, not a false live session or a successful exit.
  if(!terminal(*status) && value.returncode) return SnapshotDecodeCode::invalid_exit_status;
  auto semantic = domain::semantic_state({SessionId{value.session}, *status, value.returncode, value.signal, value.watching, value.has_deadline, value.has_wake,
                                          value.truncated, Duration{value.elapsed}, Duration{value.remaining}, Duration{value.wake_remaining},
                                          std::move(value.error), std::move(value.observation_error)});
  if(!semantic) return SnapshotDecodeCode::clock_overflow;
  auto session = value.session ? std::optional<SessionId>{SessionId{value.session}} : std::nullopt;
  return PassiveSnapshot{std::move(value.epoch),
                         session,
                         std::move(value.output),
                         RequestId{value.request},
                         EventSequence{value.sequence},
                         WatchGeneration{value.watch},
                         *status,
                         {ByteCursor{value.stdout_bytes}, ByteCursor{value.stderr_bytes}},
                         std::move(*semantic)};
}
} // namespace pal::shell::contract
