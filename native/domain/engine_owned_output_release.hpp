#pragma once
#ifdef PAL_SHELL_GENERATED_CLOCK
#define SM_DEF "native/domain/owned_output_release.inc"
#include "jacquard/machine.hpp"
namespace portal::pal_shell {
class EngineOwnedOutputRelease {
  struct Machine : jacquard::ShellOwnedOutputRelease::Machine<Machine> {
    template <Event E> using payload_type = std::conditional_t<E == Event::Confirm, bool, void>;
    struct Rules {
      bool operator()(guard_t<State::Releasing, Event::Confirm, State::Released>, const Machine&, bool confirmed) const noexcept { return confirmed; }
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine&) const noexcept { return true; }
      bool operator()(trans_t<State::Releasing, Event::Confirm, State::Released>, Machine&, bool) const noexcept { return true; }
    };
    using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  [[nodiscard]] bool attempt() noexcept { return machine_.dispatch<Machine::Event::Attempt>(); }
  [[nodiscard]] bool confirm(bool receipt) noexcept { return machine_.dispatch<Machine::Event::Confirm>(receipt); }
  [[nodiscard]] bool started() const noexcept { return machine_.state() != Machine::State::Retained; }
};
}
#else
namespace portal::pal_shell {
class EngineOwnedOutputRelease {
  bool started_ = false, released_ = false;

public:
  [[nodiscard]] bool attempt() noexcept {
    if(released_) return false;
    started_ = true;
    return true;
  }
  [[nodiscard]] bool confirm(bool receipt) noexcept {
    if(!started_ || released_ || !receipt) return false;
    released_ = true;
    return true;
  }
  [[nodiscard]] bool started() const noexcept { return started_; }
};
}
#endif
