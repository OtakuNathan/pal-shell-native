#pragma once
#define SM_DEF "native/domain/transport_capability.inc"
#include "jacquard/machine.hpp"
namespace pal::shell::domain {
class TransportCapability final {
  struct Machine : jacquard::ShellTransportCapability::Machine<Machine> {
    struct Rules {
      template <State F, Event E, State T> bool operator()(trans_t<F,E,T>, Machine&) const noexcept { return true; }
    };
    using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;
public:
  using State = Machine::State;
  State state() const noexcept { return machine_.state(); }
  bool begin() noexcept { return machine_.dispatch<Machine::Event::Begin>(); }
  bool end() noexcept { return machine_.dispatch<Machine::Event::End>(); }
  bool cancel() noexcept { return machine_.dispatch<Machine::Event::Cancel>(); }
  bool revoke() noexcept { return machine_.dispatch<Machine::Event::Revoke>(); }
  bool release() noexcept { return machine_.dispatch<Machine::Event::Release>(); }
};
}
