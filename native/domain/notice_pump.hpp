#pragma once
#define SM_DEF "native/domain/notice_pump.inc"
#include "jacquard/machine.hpp"
namespace pal::shell::domain {
class NoticePump final {
  struct Machine : jacquard::ShellNoticePump::Machine<Machine> {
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
  bool kick() noexcept { return machine_.dispatch<Machine::Event::Kick>(); }
  bool submit() noexcept { return machine_.dispatch<Machine::Event::Submit>(); }
  bool inline_done() noexcept { return machine_.dispatch<Machine::Event::InlineDone>(); }
  bool suspended() noexcept { return machine_.dispatch<Machine::Event::Suspended>(); }
  bool async_done() noexcept { return machine_.dispatch<Machine::Event::AsyncDone>(); }
  bool empty() noexcept { return machine_.dispatch<Machine::Event::Empty>(); }
  bool stop() noexcept { return machine_.dispatch<Machine::Event::Stop>(); }
};
}
