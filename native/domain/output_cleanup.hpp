#pragma once
#include <cstdint>
#define SM_DEF "native/domain/output_cleanup.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {

// Cleanup-only bookkeeping. Does not own or execute the external release.
// The caller supplies evidence of the result of the cleanup attempt.
class OutputCleanup final {
  struct Machine : jacquard::ShellOutputCleanup::Machine<Machine> {
    std::uint32_t attempts = 0;
    std::uint32_t maximum = 0;
    bool covered = false;
    struct Rules {
      template <State F, Event E, State T> bool operator()(guard_t<F, E, T>, const Machine& self) const noexcept {
        if constexpr(E == Event::Confirmed || E == Event::Exhaust) return self.attempts < self.maximum;
        if constexpr(E == Event::Retry) {
          if(self.attempts >= self.maximum) return false;
          if constexpr(T == State::Exhausted) return self.attempts + 1 == self.maximum;
          return self.attempts + 1 < self.maximum;
        }
        return true;
      }
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine& self) const noexcept {
        if constexpr(E == Event::CommitSuccess) self.covered = true;
        if constexpr(E == Event::Confirmed || E == Event::Retry || E == Event::Exhaust) ++self.attempts;
        return true;
      }
    };
    using Hooks = jacquard::overload<Rules, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  enum class Attempt { confirmed, retryable, failed };
  using State = Machine::State;
  explicit OutputCleanup(std::uint32_t maximum) noexcept { machine_.maximum = maximum; }
  [[nodiscard]] bool commit(bool delivered) noexcept {
    if(!machine_.maximum) return false;
    return delivered ? machine_.dispatch<Machine::Event::CommitSuccess>() : machine_.dispatch<Machine::Event::CommitFailure>();
  }
  [[nodiscard]] bool record(Attempt outcome) noexcept {
    switch(outcome) {
    case Attempt::confirmed:
      return machine_.dispatch<Machine::Event::Confirmed>();
    case Attempt::retryable:
      return machine_.dispatch<Machine::Event::Retry>();
    case Attempt::failed:
      return machine_.dispatch<Machine::Event::Exhaust>();
    }
    return false;
  }
  [[nodiscard]] bool close() noexcept { return machine_.dispatch<Machine::Event::Close>(); }
  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] bool covered() const noexcept { return machine_.covered; }
  [[nodiscard]] std::uint32_t attempts() const noexcept { return machine_.attempts; }
};
}
