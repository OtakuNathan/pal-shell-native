#pragma once
#define SM_DEF "native/domain/rpc_pending.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// Exactly-once settlement and delivery gate for one in-flight RPC request.
class RpcPendingLifecycle final {
  struct Machine final : jacquard::ShellRpcPending::Machine<Machine> {
    struct Rules {
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine&) const noexcept { return true; }
    };
    using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  using State = Machine::State;
  [[nodiscard]] bool settle() noexcept { return machine_.dispatch<Machine::Event::Settle>(); }
  [[nodiscard]] bool deliver() noexcept { return machine_.dispatch<Machine::Event::Deliver>(); }
  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] bool active() const noexcept { return state() == State::Active; }
  [[nodiscard]] bool settled() const noexcept { return state() == State::Settled || state() == State::Delivered; }
  [[nodiscard]] bool delivered() const noexcept { return state() == State::Delivered; }
};
} // namespace pal::shell::domain
