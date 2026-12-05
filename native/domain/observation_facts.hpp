#pragma once
#include "native/contract/receipt.hpp"
#include <limits>

namespace pal::shell::domain {
using contract::Duration;
using contract::ProcessState;
using contract::SessionId;
using contract::WatchGeneration;

// The dynamic guards are separate from the generated delivery topology.
// Inputs are facts captured by the owner, not declarations by a peer.
struct CurrentObservationFacts {
  bool watching;
  WatchGeneration retained_watch;
  WatchGeneration observed_watch;
  ProcessState retained_state;
  ProcessState observed_state;
};
[[nodiscard]] constexpr bool observation_is_current(CurrentObservationFacts facts) noexcept {
  return facts.watching && facts.observed_watch >= facts.retained_watch &&
         (!(contract::terminal(facts.retained_state) || facts.retained_state == ProcessState::terminating) || contract::terminal(facts.observed_state));
}

enum class ClockState : std::uint8_t { hidden, due, scheduled };
struct SemanticClock {
  ClockState state;
  Duration elapsed_deadline;
  constexpr bool operator==(const SemanticClock&) const noexcept = default;
};
struct ClockObservation {
  bool present;
  bool visible;
  Duration elapsed;
  Duration remaining;
};
[[nodiscard]] constexpr std::optional<SemanticClock> semantic_clock(ClockObservation in) noexcept {
  if(!in.present || !in.visible) return SemanticClock{ClockState::hidden, Duration{}};
  if(!in.remaining.present()) return SemanticClock{ClockState::due, Duration{}};
  if(in.remaining.value() > std::numeric_limits<std::uint64_t>::max() - in.elapsed.value()) return std::nullopt;
  return SemanticClock{ClockState::scheduled, Duration{in.elapsed.value() + in.remaining.value()}};
}

// Only semantic change should advance revision. Elapsed time by itself
// must not invalidate a prepared observation nor create a ready event.
struct SemanticObservation {
  SessionId session;
  ProcessState process;
  std::optional<std::int32_t> returncode;
  std::int32_t signal;
  bool watching;
  bool has_deadline;
  bool has_wake;
  bool truncated;
  SemanticClock deadline;
  SemanticClock wake;
  std::optional<std::string> error;
  std::optional<std::string> observation_error;
  bool operator==(const SemanticObservation&) const noexcept = default;
};

struct ObservationFacts {
  SessionId session;
  ProcessState process;
  std::optional<std::int32_t> returncode;
  std::int32_t signal;
  bool watching;
  bool has_deadline;
  bool has_wake;
  bool truncated;
  Duration elapsed;
  Duration remaining;
  Duration wake_remaining;
  std::optional<std::string> error;
  std::optional<std::string> observation_error;
};
[[nodiscard]] inline std::optional<SemanticObservation> semantic_state(ObservationFacts value) noexcept {
  auto deadline = semantic_clock({value.has_deadline, !contract::terminal(value.process), value.elapsed, value.remaining});
  auto wake = semantic_clock({value.has_wake, true, value.elapsed, value.wake_remaining});
  if(!deadline || !wake) return std::nullopt;
  return SemanticObservation{value.session,  value.process,   value.returncode, value.signal, value.watching,         value.has_deadline,
                             value.has_wake, value.truncated, *deadline,        *wake,        std::move(value.error), std::move(value.observation_error)};
}
} // namespace pal::shell::domain
