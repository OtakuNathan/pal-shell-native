#pragma once
#define SM_DEF "native/domain/slot_permit.inc"
#include "jacquard/machine.hpp"
namespace pal::shell::domain {
class SlotPermit final {
  struct Machine : jacquard::ShellSlotPermit::Machine<Machine> {
    struct Rules {
      template <State F, Event E, State T>
      bool operator()(trans_t<F,E,T>, Machine&) const noexcept { return true; }
    };
    using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;
public:
  using State = Machine::State;
  State state() const noexcept { return machine_.state(); }
  bool queue() noexcept { return machine_.dispatch<Machine::Event::Queue>(); }
  bool grant() noexcept { return machine_.dispatch<Machine::Event::Grant>(); }
  bool acknowledge() noexcept { return machine_.dispatch<Machine::Event::Acknowledge>(); }
  bool cancel() noexcept { return machine_.dispatch<Machine::Event::Cancel>(); }
  bool reject() noexcept { return machine_.dispatch<Machine::Event::Reject>(); }
  bool retire() noexcept { return machine_.dispatch<Machine::Event::Retire>(); }
};
}
