#pragma once
#include <cstdint>
#define SM_DEF "native/domain/rpc_channel.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// Owner-lane physical lifetime for a libuv RPC channel with up to MaxHandles
// libuv handles (e.g., 3 for multiplexed channel, 2 for one-shot exchange).
// Closed requires all initialized handles to be joined.
template <std::uint8_t MaxHandles> class BasicRpcChannelLifecycle final {
  static_assert(MaxHandles >= 1 && MaxHandles <= 3);
  struct Machine final : jacquard::ShellRpcChannel::Machine<Machine> {
    using Base = jacquard::ShellRpcChannel::Machine<Machine>;
    using State = typename Base::State;
    using Event = typename Base::Event;
    std::uint8_t open_handles = 0;
    struct Rules {
      template <State F, Event E, State T> bool operator()(typename Base::template guard_t<F, E, T>, const Machine& self) const noexcept {
        if constexpr(E == Event::HandleInit) return self.open_handles < MaxHandles;
        else if constexpr(E == Event::Ready) return self.open_handles == MaxHandles;
        else if constexpr(E == Event::Close) return self.open_handles > 0;
        else if constexpr(E == Event::CloseEmpty) return self.open_handles == 0;
        else if constexpr(E == Event::HandleClosed) return self.open_handles > 1;
        else if constexpr(E == Event::HandleClosedLast) return self.open_handles == 1;
        else return true;
      }
      template <State F, Event E, State T> bool operator()(typename Base::template trans_t<F, E, T>, Machine& self) const noexcept {
        if constexpr(E == Event::HandleInit) ++self.open_handles;
        else if constexpr(E == Event::HandleClosed || E == Event::HandleClosedLast) --self.open_handles;
        return true;
      }
    };
    using Hooks = jacquard::overload<Rules, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  using State = typename Machine::State;
  [[nodiscard]] bool handle_init() noexcept { return machine_.template dispatch<Machine::Event::HandleInit>(); }
  [[nodiscard]] bool ready() noexcept { return machine_.template dispatch<Machine::Event::Ready>(); }
  [[nodiscard]] bool begin_close() noexcept {
    return machine_.open_handles > 0 ? machine_.template dispatch<Machine::Event::Close>() : machine_.template dispatch<Machine::Event::CloseEmpty>();
  }
  [[nodiscard]] bool handle_closed() noexcept {
    return machine_.open_handles > 1 ? machine_.template dispatch<Machine::Event::HandleClosed>()
                                     : machine_.template dispatch<Machine::Event::HandleClosedLast>();
  }
  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] std::uint8_t open_handles() const noexcept { return machine_.open_handles; }
  [[nodiscard]] bool open() const noexcept { return state() == State::Open; }
  [[nodiscard]] bool closing_or_closed() const noexcept { return state() == State::Closing || state() == State::Closed; }
  [[nodiscard]] bool closed() const noexcept { return state() == State::Closed; }
};

using RpcChannelLifecycle = BasicRpcChannelLifecycle<3>;
using RpcExchangeLifecycle = BasicRpcChannelLifecycle<2>;
} // namespace pal::shell::domain
