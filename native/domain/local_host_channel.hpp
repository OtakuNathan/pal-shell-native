#pragma once
#define SM_DEF "native/domain/local_host_channel.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// Owner-lane physical lifetime of a nonblocking local host channel.
// Open requires an active libuv poll handle; Joined requires physical uv_close.
class LocalHostChannelLifecycle final {
  struct Machine final : jacquard::ShellLocalHostChannel::Machine<Machine> {
    struct Rules {
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine&) const noexcept { return true; }
    };
    using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  using State = Machine::State;
  [[nodiscard]] bool attach() noexcept { return machine_.dispatch<Machine::Event::Attach>(); }
  [[nodiscard]] bool fail() noexcept { return machine_.dispatch<Machine::Event::Fail>(); }
  [[nodiscard]] bool handle_closed() noexcept { return machine_.dispatch<Machine::Event::HandleClosed>(); }
  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] bool open() const noexcept { return state() == State::Open; }
  [[nodiscard]] bool closing_or_joined() const noexcept { return state() == State::Closing || state() == State::Joined; }
  [[nodiscard]] bool joined() const noexcept { return state() == State::Joined; }
};
} // namespace pal::shell::domain
