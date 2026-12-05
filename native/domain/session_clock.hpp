#pragma once

#include "native/contract/session_clock.hpp"
#include <limits>
#define SM_DEF "native/domain/session_clock.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// One owner lane. No callbacks or OS work in the reducer. Guard failure
// changes neither the state nor any clock field; the caller owns effects.
class SessionClock final {
  struct Machine final : jacquard::ShellSessionClock::Machine<Machine> {
    struct Input {
      MonotonicTime now{};
      Duration wait{};
      Duration delta{};
      WatchGeneration generation{};
    };
    template <Event> using payload_type = Input;
    MonotonicTime started{};
    MonotonicTime deadline{};
    MonotonicTime wake{};
    WatchGeneration generation{};

    static constexpr bool can_add(std::uint64_t base, std::uint64_t delta) noexcept { return delta <= std::numeric_limits<std::uint64_t>::max() - base; }

    [[nodiscard]] bool running() const noexcept { return state() == State::RunningWatched || state() == State::RunningUnwatched; }
    [[nodiscard]] bool available(MonotonicTime now) const noexcept { return running() && (!deadline.present() || now < deadline); }
    [[nodiscard]] ClockCode extend_code(Duration delta) const noexcept {
      if(!deadline.present()) return ClockCode::no_deadline;
      if(!delta.present() || !can_add(deadline.value(), delta.value())) return ClockCode::invalid_extension;
      return ClockCode::applied;
    }
    [[nodiscard]] ClockCode validate(Event event, Input in) const noexcept {
      switch(event) {
      case Event::Start:
        if(state() != State::Created) return ClockCode::already_started;
        return can_add(in.now.value(), in.delta.value()) ? ClockCode::applied : ClockCode::overflow;
      case Event::Watch:
        if(!available(in.now)) return ClockCode::not_running;
        if(!in.wait.present() || in.wait.value() > 300000) return ClockCode::invalid_wait;
        if(!can_add(in.now.value(), in.wait.value()) || !can_add(generation.value(), 1)) return ClockCode::overflow;
        return in.delta.present() ? extend_code(in.delta) : ClockCode::applied;
      case Event::Extend:
        return available(in.now) ? extend_code(in.delta) : ClockCode::not_running;
      case Event::Unwatch:
        if(state() == State::Created) return ClockCode::invalid_transition;
        return can_add(generation.value(), 1) ? ClockCode::applied : ClockCode::overflow;
      case Event::Stop:
        return ClockCode::applied;
      case Event::Fire:
        return state() == State::RunningWatched && available(in.now) && wake.present() && in.now >= wake && generation == in.generation ? ClockCode::applied
                                                                                                                                        : ClockCode::stale_wake;
      default:
        return ClockCode::invalid_transition;
      }
    }
    struct Rules {
      template <State F, Event E, State T> bool operator()(guard_t<F, E, T>, const Machine& self, Input in) const noexcept {
        return self.validate(E, in) == ClockCode::applied;
      }
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine& self, Input in) const noexcept {
        if constexpr(E == Event::Start) {
          self.started = in.now;
          self.deadline = in.delta.present() ? MonotonicTime{in.now.value() + in.delta.value()} : MonotonicTime{};
        } else if constexpr(E == Event::Watch) {
          if(in.delta.present()) self.deadline = MonotonicTime{self.deadline.value() + in.delta.value()};
          self.wake = MonotonicTime{in.now.value() + in.wait.value()};
          self.generation = WatchGeneration{self.generation.value() + 1};
        } else if constexpr(E == Event::Extend) {
          self.deadline = MonotonicTime{self.deadline.value() + in.delta.value()};
        } else if constexpr(E == Event::Unwatch) {
          self.wake = MonotonicTime{};
          self.generation = WatchGeneration{self.generation.value() + 1};
        } else if constexpr(E == Event::Stop || E == Event::Fire) {
          self.wake = MonotonicTime{};
        }
        return true;
      }
    };
    using Hooks = jacquard::overload<Rules, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  using Event = Machine::Event;
  using State = Machine::State;
  Machine machine_;

  template <Event E> [[nodiscard]] ClockCode apply(Machine::Input in = {}) noexcept {
    if(machine_.template dispatch<E>(in)) return ClockCode::applied;
    const auto reason = machine_.validate(E, in);
    return reason == ClockCode::applied ? ClockCode::invalid_transition : reason;
  }

public:
  [[nodiscard]] ClockCode start(MonotonicTime now, Duration budget) noexcept { return apply<Event::Start>({.now = now, .delta = budget}); }
  [[nodiscard]] ClockCode watch(MonotonicTime now, Duration wait, Duration extension = {}) noexcept {
    return apply<Event::Watch>({.now = now, .wait = wait, .delta = extension});
  }
  [[nodiscard]] ClockCode extend(MonotonicTime now, Duration extension) noexcept { return apply<Event::Extend>({.now = now, .delta = extension}); }
  [[nodiscard]] ClockCode unwatch() noexcept { return apply<Event::Unwatch>(); }
  [[nodiscard]] ClockCode stop() noexcept { return apply<Event::Stop>(); }
  [[nodiscard]] ClockCode fire(MonotonicTime now, WatchGeneration generation) noexcept { return apply<Event::Fire>({.now = now, .generation = generation}); }
  [[nodiscard]] ClockSnapshot snapshot() const noexcept {
    auto state = machine_.state();
    return {machine_.started,
            machine_.deadline,
            machine_.wake,
            machine_.generation,
            state == State::Created || state == State::RunningWatched || state == State::StoppedWatched,
            state == State::StoppedWatched || state == State::StoppedUnwatched};
  }
};
} // namespace pal::shell::domain
