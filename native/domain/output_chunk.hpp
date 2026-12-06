#pragma once
#define SM_DEF "native/domain/output_chunk.inc"
#include "jacquard/machine.hpp"
namespace pal::shell::domain {
class OutputChunk final {
  struct Machine : jacquard::ShellOutputChunk::Machine<Machine> {
    struct Rules {
      template<State F, Event E, State T> bool operator()(trans_t<F,E,T>, Machine&) const noexcept { return true; }
    };
    using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;
public:
  using State = Machine::State;
  State state() const noexcept { return machine_.state(); }
  bool start() noexcept { return machine_.dispatch<Machine::Event::Start>(); }
  bool opened() noexcept { return machine_.dispatch<Machine::Event::Opened>(); }
  bool open_failed() noexcept { return machine_.dispatch<Machine::Event::OpenFailed>(); }
  bool read() noexcept { return machine_.dispatch<Machine::Event::Read>(); }
  bool progress() noexcept { return machine_.dispatch<Machine::Event::Progress>(); }
  bool finish() noexcept { return machine_.dispatch<Machine::Event::Finish>(); }
  bool closed() noexcept { return machine_.dispatch<Machine::Event::Closed>(); }
  bool join() noexcept { return machine_.dispatch<Machine::Event::Join>(); }
};
}
