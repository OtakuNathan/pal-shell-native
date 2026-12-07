#pragma once
#include <cstdint>
#define SM_DEF "native/domain/common_worker.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// Owner-lane lifecycle for CommonWorkerService: draining blocks new admission
// while allowing active operations to settle; Closed requires active_ops == 0.
class CommonWorkerLifecycle final {
  struct Machine final : jacquard::ShellCommonWorker::Machine<Machine> {
    std::uint32_t active_ops = 0;
    static constexpr std::uint32_t max_active = 100000;
    struct Rules {
      template <State F, Event E, State T> bool operator()(guard_t<F, E, T>, const Machine& self) const noexcept {
        if constexpr(E == Event::AdmitOp) return self.active_ops < max_active;
        else if constexpr(E == Event::SettleOp) return self.active_ops > 0;
        else if constexpr(E == Event::BeginClose) return self.active_ops > 0;
        else if constexpr(E == Event::BeginCloseIdle) return self.active_ops == 0;
        else if constexpr(E == Event::FinishClose) return self.active_ops == 0;
        else return true;
      }
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine& self) const noexcept {
        if constexpr(E == Event::AdmitOp) ++self.active_ops;
        else if constexpr(E == Event::SettleOp) --self.active_ops;
        return true;
      }
    };
    using Hooks = jacquard::overload<Rules, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  using State = Machine::State;
  [[nodiscard]] bool begin_drain() noexcept { return machine_.dispatch<Machine::Event::BeginDrain>(); }
  [[nodiscard]] bool resume_open() noexcept { return machine_.dispatch<Machine::Event::ResumeOpen>(); }
  [[nodiscard]] bool admit_op() noexcept { return machine_.dispatch<Machine::Event::AdmitOp>(); }
  [[nodiscard]] bool settle_op() noexcept { return machine_.dispatch<Machine::Event::SettleOp>(); }
  [[nodiscard]] bool begin_close() noexcept {
    return machine_.active_ops > 0 ? machine_.dispatch<Machine::Event::BeginClose>() : machine_.dispatch<Machine::Event::BeginCloseIdle>();
  }
  [[nodiscard]] bool finish_close() noexcept { return machine_.dispatch<Machine::Event::FinishClose>(); }
  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] std::uint32_t active_ops() const noexcept { return machine_.active_ops; }
  [[nodiscard]] bool open() const noexcept { return state() == State::Open; }
  [[nodiscard]] bool draining() const noexcept { return state() == State::Draining; }
  [[nodiscard]] bool closing_or_closed() const noexcept { return state() == State::Closing || state() == State::Closed; }
  [[nodiscard]] bool closed() const noexcept { return state() == State::Closed; }
};
} // namespace pal::shell::domain
