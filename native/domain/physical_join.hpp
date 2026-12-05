#pragma once
#include <cstdint>
#include <limits>
#define SM_DEF "native/domain/physical_join.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// Owner-lane handle ledger. Each successful OS registration creates one
// physical obligation; only the corresponding close receipt removes it.
// A logical retirement is not a destruction permission while any pin remains.
class PhysicalJoin final {
  struct Machine final : jacquard::ShellPhysicalJoin::Machine<Machine> {
    std::uint32_t pins = 0;
    struct Rules {
      template <State F, Event E, State T> bool operator()(guard_t<F, E, T>, const Machine& self) const noexcept {
        if constexpr(E == Event::Pin) return self.pins < std::numeric_limits<std::uint32_t>::max();
        if constexpr(E == Event::Retire) {
          if constexpr(T == State::Joined) return self.pins == 0;
          return self.pins > 0;
        }
        if constexpr(E == Event::Unpin) {
          if constexpr(F == State::Attached) return self.pins > 0;
          if constexpr(T == State::Joined) return self.pins == 1;
          return self.pins > 1;
        }
        return false;
      }
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine& self) const noexcept {
        if constexpr(E == Event::Pin) ++self.pins;
        if constexpr(E == Event::Unpin) --self.pins;
        return true;
      }
    };
    using Hooks = jacquard::overload<Rules, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  using State = Machine::State;
  [[nodiscard]] bool pin() noexcept { return machine_.dispatch<Machine::Event::Pin>(); }
  [[nodiscard]] bool unpin() noexcept { return machine_.dispatch<Machine::Event::Unpin>(); }
  [[nodiscard]] bool retire() noexcept { return machine_.dispatch<Machine::Event::Retire>(); }
  [[nodiscard]] std::uint32_t outstanding() const noexcept { return machine_.pins; }
  [[nodiscard]] bool joined() const noexcept { return machine_.state() == State::Joined; }
  [[nodiscard]] State state() const noexcept { return machine_.state(); }
};
}
