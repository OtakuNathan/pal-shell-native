#pragma once
#include <cstdint>
#define SM_DEF "native/domain/hub_registry.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// Owner-lane lifecycle for native Hub target registry & dispatch gating.
// Targets may only be added while Configuring; Closed requires active == 0.
class HubRegistryLifecycle final {
  struct Machine final : jacquard::ShellHubRegistry::Machine<Machine> {
    std::uint32_t active = 0;
    static constexpr std::uint32_t max_active = 4096;
    struct Rules {
      template <State F, Event E, State T> bool operator()(guard_t<F, E, T>, const Machine& self) const noexcept {
        if constexpr(E == Event::BeginDispatch) return self.active < max_active;
        else if constexpr(E == Event::EndDispatch) return self.active > 0;
        else if constexpr(E == Event::BeginClose) return self.active > 0;
        else if constexpr(E == Event::BeginCloseIdle) return self.active == 0;
        else if constexpr(E == Event::FinishClose) return self.active == 0;
        else return true;
      }
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine& self) const noexcept {
        if constexpr(E == Event::BeginDispatch) ++self.active;
        else if constexpr(E == Event::EndDispatch) --self.active;
        return true;
      }
    };
    using Hooks = jacquard::overload<Rules, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  using State = Machine::State;
  [[nodiscard]] bool add_target() noexcept { return machine_.dispatch<Machine::Event::AddTarget>(); }
  [[nodiscard]] bool upsert_target() noexcept { return machine_.dispatch<Machine::Event::UpsertTarget>(); }
  [[nodiscard]] bool freeze() noexcept { return machine_.dispatch<Machine::Event::Freeze>(); }
  [[nodiscard]] bool begin_dispatch() noexcept { return machine_.dispatch<Machine::Event::BeginDispatch>(); }
  [[nodiscard]] bool end_dispatch() noexcept { return machine_.dispatch<Machine::Event::EndDispatch>(); }
  [[nodiscard]] bool begin_close() noexcept {
    return machine_.active > 0 ? machine_.dispatch<Machine::Event::BeginClose>() : machine_.dispatch<Machine::Event::BeginCloseIdle>();
  }
  [[nodiscard]] bool finish_close() noexcept { return machine_.dispatch<Machine::Event::FinishClose>(); }
  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] std::uint32_t active() const noexcept { return machine_.active; }
  [[nodiscard]] bool open() const noexcept { return state() == State::Open; }
  [[nodiscard]] bool closed() const noexcept { return state() == State::Closed; }
};
} // namespace pal::shell::domain
