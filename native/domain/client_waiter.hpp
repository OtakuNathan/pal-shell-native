#pragma once
#define SM_DEF "native/domain/client_waiter.inc"
#include "jacquard/machine.hpp"
namespace pal::shell::domain {
class ClientWaiter final {
  struct Machine : jacquard::ShellClientWaiter::Machine<Machine> {
    struct Rules {
      template <State F, Event E, State T> bool operator()(trans_t<F,E,T>, Machine&) const noexcept { return true; }
    };
    using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;
public:
  bool complete() noexcept { return machine_.dispatch<Machine::Event::Complete>(); }
  bool retire() noexcept { return machine_.dispatch<Machine::Event::Retire>(); }
  bool waiting() const noexcept { return machine_.state() == Machine::State::Awaiting; }
};
}
