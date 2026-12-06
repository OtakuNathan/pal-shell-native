#pragma once
#define SM_DEF "native/domain/file_logical_lane.inc"
#include "jacquard/machine.hpp"
namespace pal::shell::domain {
class FileLogicalLanePhase final {
  struct Machine : jacquard::ShellFileLogicalLane::Machine<Machine> {
    struct Rules {
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine&) const noexcept { return true; }
    };
    using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  using State = Machine::State;
  State state() const noexcept { return machine_.state(); }
  bool fault() noexcept { return machine_.dispatch<Machine::Event::Fault>(); }
  bool close() noexcept { return machine_.dispatch<Machine::Event::Close>(); }
  bool join() noexcept { return machine_.dispatch<Machine::Event::Join>(); }
};
}
