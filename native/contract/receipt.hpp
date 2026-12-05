#pragma once
#include "native/contract/identity.hpp"
#include <variant>

namespace pal::shell::contract {

// Independently report submission, process and delivery facts. A failed
// transfer is not evidence that an already admitted operation did not run.
enum class Extent : std::uint8_t { not_started, not_applied, applied, unknown };
enum class ProcessState : std::uint8_t { running, terminating, exited, cancelled, timed_out, failed };
enum class DeliveryState : std::uint8_t { pending, committed, failed };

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
