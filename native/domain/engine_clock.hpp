#pragma once
#include "native/contract/session_clock.hpp"
#include <cstdint>
#include <string_view>
#ifdef PAL_SHELL_GENERATED_CLOCK
#include "native/domain/session_clock.hpp"
#else
#include "session_lifecycle.h"
#include <string>
#endif

namespace portal::pal_shell {
using ClockCode = ::pal::shell::domain::ClockCode;

// Existing compatibility diagnostics; normal native rejection stays typed.
[[nodiscard]] constexpr std::string_view clock_diagnostic(ClockCode code) noexcept {
  switch(code) {
  case ClockCode::applied:
    return {};
  case ClockCode::not_running:
    return "session_not_running: deadline reached or termination begun";
  case ClockCode::no_deadline:
    return "no_deadline: session has no finite deadline";
  case ClockCode::invalid_extension:
    return "invalid_extension: positive non-overflowing delta required";
  case ClockCode::invalid_wait:
    return "invalid_wait: use 1..300000 milliseconds";
  case ClockCode::overflow:
    return "clock_overflow: clock or generation cannot advance";
  default:
    return "invalid_clock_transition: engine lifecycle contract rejected";
  }
}
class EngineClockOutcome final {
  ClockCode code_;
#ifndef PAL_SHELL_GENERATED_CLOCK
  std::string legacy_error_;
#endif
public:
  explicit EngineClockOutcome(ClockCode code) noexcept : code_(code) {}
#ifndef PAL_SHELL_GENERATED_CLOCK
  explicit EngineClockOutcome(std::string legacy_error) noexcept : code_(ClockCode::invalid_transition), legacy_error_(std::move(legacy_error)) {}
#endif
  [[nodiscard]] bool applied() const noexcept { return code_ == ClockCode::applied; }
  [[nodiscard]] ClockCode code() const noexcept { return code_; }
  [[nodiscard]] std::string_view diagnostic() const noexcept {
#ifndef PAL_SHELL_GENERATED_CLOCK
    if(!legacy_error_.empty()) return legacy_error_;
#endif
    return clock_diagnostic(code_);
  }
};

// Temporary bridge to the existing Engine event and transport ABI.
// No independent clock state is stored in the bridge.
struct EngineClockView {
  std::uint64_t started, deadline, wake, generation;
  bool watching, stopped;
};

#ifdef PAL_SHELL_GENERATED_CLOCK
class EngineClock final {
  using MonotonicTime = ::pal::shell::contract::MonotonicTime;
  using Duration = ::pal::shell::contract::Duration;
  using WatchGeneration = ::pal::shell::contract::WatchGeneration;
  ::pal::shell::domain::SessionClock clock_;

public:
  [[nodiscard]] EngineClockOutcome start(std::uint64_t now, std::uint64_t budget) noexcept {
    return EngineClockOutcome{clock_.start(MonotonicTime{now}, Duration{budget})};
  }
  [[nodiscard]] EngineClockOutcome extend(std::uint64_t now, std::uint64_t delta) noexcept {
    return EngineClockOutcome{clock_.extend(MonotonicTime{now}, Duration{delta})};
  }
  [[nodiscard]] EngineClockOutcome watch(std::uint64_t now, std::uint64_t wait, std::uint64_t delta) noexcept {
    return EngineClockOutcome{clock_.watch(MonotonicTime{now}, Duration{wait}, Duration{delta})};
  }
  [[nodiscard]] EngineClockOutcome unwatch() noexcept { return EngineClockOutcome{clock_.unwatch()}; }
  [[nodiscard]] EngineClockOutcome stop() noexcept { return EngineClockOutcome{clock_.stop()}; }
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
private:
  template <class F> static EngineClockOutcome legacy_call(F operation) {
    try {
      operation();
      return EngineClockOutcome{ClockCode::applied};
    } catch(const std::exception& error) { return EngineClockOutcome{std::string(error.what())}; }
  }

public:
  [[nodiscard]] EngineClockOutcome start(std::uint64_t now, std::uint64_t budget) {
    return legacy_call([=, this] { SessionLifecycle::start(now, budget); });
  }
  [[nodiscard]] EngineClockOutcome extend(std::uint64_t now, std::uint64_t delta) {
    return legacy_call([=, this] { SessionLifecycle::extend(now, delta); });
  }
  [[nodiscard]] EngineClockOutcome watch(std::uint64_t now, std::uint64_t wait, std::uint64_t delta) {
    return legacy_call([=, this] { SessionLifecycle::watch(now, wait, delta); });
  }
  [[nodiscard]] EngineClockOutcome unwatch() {
    return legacy_call([this] { SessionLifecycle::unwatch(); });
  }
  [[nodiscard]] EngineClockOutcome stop() {
    return legacy_call([this] { SessionLifecycle::stop(); });
  }
  [[nodiscard]] EngineClockView view() const noexcept { return {started, deadline, wake, generation, watching, stopped}; }
};
#endif
}
