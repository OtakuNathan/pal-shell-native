#pragma once
#include "native/contract/receipt.hpp"
#include <limits>
#include <exception>

namespace pal::shell::domain {
// A cause is an observed fact; it is not another lifecycle machine. The
// existing generated result/clock machines decide whether a process has
// finished. The first stop cause remains authoritative.
enum class StopCause : std::uint8_t { none, cancelled, deadline };
[[nodiscard]] constexpr StopCause first_stop_cause(StopCause observed, StopCause incoming) noexcept {
  return observed == StopCause::none ? incoming : observed;
}

struct ExitStatus {
  int returncode;
  int signal;
  constexpr bool operator==(const ExitStatus&) const noexcept = default;
};

struct ProcessObservationFacts {
  bool finished;
  bool has_execution_error;
  StopCause stop;
};
[[nodiscard]] constexpr contract::ProcessState process_state(ProcessObservationFacts facts) noexcept {
  using contract::ProcessState;
  if(!facts.finished) return facts.stop == StopCause::none ? ProcessState::running : ProcessState::terminating;
  if(facts.has_execution_error) return ProcessState::failed;
  switch(facts.stop) {
  case StopCause::none:
    return ProcessState::exited;
  case StopCause::cancelled:
    return ProcessState::cancelled;
  case StopCause::deadline:
    return ProcessState::timed_out;
  }
  std::terminate();
}
[[nodiscard]] constexpr std::optional<contract::EventSequence> next_event_sequence(contract::EventSequence before) noexcept {
  if(before.value() == std::numeric_limits<std::uint64_t>::max()) return std::nullopt;
  return contract::EventSequence{before.value() + 1};
}
}
