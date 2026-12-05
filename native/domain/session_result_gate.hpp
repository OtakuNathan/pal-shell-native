#pragma once
#include <cstdint>
#define SM_DEF "native/domain/session_result_gate.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {

// Publication gate only. OS handle closure and physical callback joining are
// separate obligations. Published does not certify that memory is reclaimable.
class SessionResultGate final {
  enum class SettlementSource : std::uint8_t { none, reaped, spawn_failed };
  struct Machine final : jacquard::ShellSessionResultGate::Machine<Machine> {
    SettlementSource source = SettlementSource::none;
    struct DrainFacts {
      bool stdout_drained;
      bool stderr_drained;
    };
    template <Event E> using payload_type = std::conditional_t<E == Event::Reap, DrainFacts, void>;
    struct Rules {
      template <State F, State T> bool operator()(guard_t<F, Event::Reap, T>, const Machine&, DrainFacts facts) const noexcept {
        return facts.stdout_drained && facts.stderr_drained;
      }
      template <State F, State T> bool operator()(trans_t<F, Event::Reap, T>, Machine& self, DrainFacts) const noexcept {
        self.source = SettlementSource::reaped;
        return true;
      }
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine& self) const noexcept {
        if constexpr(E == Event::SpawnFailed) self.source = SettlementSource::spawn_failed;
        return true;
      }
    };
    using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  using State = Machine::State;
  [[nodiscard]] bool observed_exit() noexcept { return machine_.dispatch<Machine::Event::Exit>(); }
  [[nodiscard]] bool settled_after_reap(bool stdout_drained, bool stderr_drained) noexcept {
    return machine_.dispatch<Machine::Event::Reap>(Machine::DrainFacts{stdout_drained, stderr_drained});
  }
  [[nodiscard]] bool settled_spawn_failure() noexcept { return machine_.dispatch<Machine::Event::SpawnFailed>(); }
  [[nodiscard]] bool flow_completed() noexcept { return machine_.dispatch<Machine::Event::FlowComplete>(); }
  [[nodiscard]] bool publish() noexcept { return machine_.dispatch<Machine::Event::Publish>(); }
  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] bool exit_seen() const noexcept {
    return state() == State::ExitObserved || state() == State::ExitAndFlow || machine_.source == SettlementSource::reaped;
  }
  [[nodiscard]] bool settled() const noexcept { return state() == State::ProcessSettled || state() == State::Ready || state() == State::Published; }
  [[nodiscard]] bool flow_done() const noexcept {
    return state() == State::FlowOnly || state() == State::ExitAndFlow || state() == State::Ready || state() == State::Published;
  }
  [[nodiscard]] bool finished() const noexcept { return state() == State::Published; }
  [[nodiscard]] bool ready() const noexcept { return state() == State::Ready; }
};
}
