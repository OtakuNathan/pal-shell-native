#pragma once
#define SM_DEF "native/domain/slot_transport.inc"
#include "jacquard/machine.hpp"
namespace pal::shell::domain {
class SlotTransport final {
  struct Machine : jacquard::ShellSlotTransport::Machine<Machine> {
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
  bool publish() noexcept { return machine_.dispatch<Machine::Event::Publish>(); }
  bool retire() noexcept { return machine_.dispatch<Machine::Event::Retire>(); }
  bool graceful() noexcept { return machine_.dispatch<Machine::Event::Graceful>(); }
  bool force() noexcept { return machine_.dispatch<Machine::Event::Force>(); }
  bool beginclose() noexcept { return machine_.dispatch<Machine::Event::BeginClose>(); }
  bool detached() noexcept { return machine_.dispatch<Machine::Event::Detached>(); }
  bool uncertain() noexcept { return machine_.dispatch<Machine::Event::Uncertain>(); }
};
}
