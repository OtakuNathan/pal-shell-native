#pragma once
#include "native/contract/identity.hpp"

namespace pal::shell::domain {
using contract::Duration;
using contract::MonotonicTime;
using contract::WatchGeneration;

enum class ClockCode : std::uint8_t {
  applied,
  not_running,
  already_started,
  no_deadline,
  invalid_extension,
  invalid_wait,
  overflow,
  stale_wake,
  invalid_transition
};

struct ClockSnapshot {
  MonotonicTime started;
  MonotonicTime deadline;
  MonotonicTime wake;
  WatchGeneration generation;
  bool watching;
  bool stopped;
  constexpr bool operator==(const ClockSnapshot&) const noexcept = default;
};

} // namespace pal::shell::domain
