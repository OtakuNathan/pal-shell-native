#pragma once
#include <cstdint>

#ifdef PAL_SHELL_GENERATED_CLOCK
#include "native/domain/session_clock.hpp"
#include <stdexcept>
#else
#include "session_lifecycle.h"
#endif

namespace portal::pal_shell {

// Temporary bridge to the existing Engine event and transport ABI.
// No independent clock state is stored in the bridge.
struct EngineClockView {
  std::uint64_t started, deadline, wake, generation;
  bool watching, stopped;
};

#ifdef PAL_SHELL_GENERATED_CLOCK
class EngineClock final {
  using ClockCode = ::pal::shell::domain::ClockCode;
  using MonotonicTime = ::pal::shell::contract::MonotonicTime;
  using Duration = ::pal::shell::contract::Duration;
  using WatchGeneration = ::pal::shell::contract::WatchGeneration;

  ::pal::shell::domain::SessionClock clock_;
  // The current Engine::post and spawn adapters use exceptions to return
  // their existing wire errors. Only this legacy boundary translates codes;
  // the new clock reducer has no throwing paths.
  static void legacy_result(ClockCode code) {
    switch(code) {
    case ClockCode::applied:
      return;
    case ClockCode::not_running:
      throw std::runtime_error("session_not_running: deadline reached or termination begun");
    case ClockCode::no_deadline:
      throw std::runtime_error("no_deadline: session has no finite deadline");
    case ClockCode::invalid_extension:
      throw std::runtime_error("invalid_extension: positive non-overflowing delta required");
    case ClockCode::invalid_wait:
      throw std::runtime_error("invalid_wait: use 1..300000 milliseconds");
    case ClockCode::overflow:
      throw std::runtime_error("clock_overflow: clock or generation cannot advance");
    default:
      throw std::runtime_error("invalid_clock_transition: engine lifecycle contract rejected");
    }
  }

public:
  void start(std::uint64_t now, std::uint64_t budget) { legacy_result(clock_.start(MonotonicTime{now}, Duration{budget})); }
  void extend(std::uint64_t now, std::uint64_t delta) { legacy_result(clock_.extend(MonotonicTime{now}, Duration{delta})); }
  void watch(std::uint64_t now, std::uint64_t wait, std::uint64_t delta) { legacy_result(clock_.watch(MonotonicTime{now}, Duration{wait}, Duration{delta})); }
  void unwatch() { legacy_result(clock_.unwatch()); }
  void stop() { legacy_result(clock_.stop()); }
  [[nodiscard]] bool fire(std::uint64_t now, std::uint64_t generation) noexcept {
    return clock_.fire(MonotonicTime{now}, WatchGeneration{generation}) == ClockCode::applied;
  }
  [[nodiscard]] EngineClockView view() const noexcept {
    const auto v = clock_.snapshot();
    return {v.started.value(), v.deadline.value(), v.wake.value(), v.generation.value(), v.watching, v.stopped};
  }
};
#else
// Explicit pre-migration build profile. Never selected after a request fails.
struct EngineClock final : SessionLifecycle {
  [[nodiscard]] EngineClockView view() const noexcept { return {started, deadline, wake, generation, watching, stopped}; }
};
#endif
} // namespace portal::pal_shell
