#pragma once
#include <cstddef>
#include <cstdint>
#define SM_DEF "native/domain/host_file_scope.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// Owner-lane lifecycle, revision monotonicity, and pending/live counts for one
// host-side remote file retention scope.
class HostFileScopeLifecycle final {
  struct Machine final : jacquard::ShellHostFileScope::Machine<Machine> {
    struct Input {
      std::int64_t sync_revision = -1;
    };
    template <Event> using payload_type = Input;
    std::int64_t revision = 0;
    std::int64_t acked = -1;
    std::size_t pending = 0;
    std::size_t live = 0;
    struct Rules {
      template <State F, Event E, State T> bool operator()(guard_t<F, E, T>, const Machine& self, Input in) const noexcept {
        if constexpr(E == Event::Commit) return self.pending > 0;
        else if constexpr(E == Event::Discard) return self.pending > 0;
        else if constexpr(E == Event::RetireResult) return self.live > 0;
        else if constexpr(E == Event::AckSync) return in.sync_revision >= 0 && in.sync_revision <= self.revision && in.sync_revision >= self.acked;
        else return true;
      }
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine& self, Input in) const noexcept {
        if constexpr(E == Event::Stage) {
          ++self.pending;
          ++self.revision;
        } else if constexpr(E == Event::Commit) {
          --self.pending;
          ++self.live;
          ++self.revision;
        } else if constexpr(E == Event::Discard) {
          --self.pending;
          ++self.revision;
        } else if constexpr(E == Event::RetireResult) {
          --self.live;
          ++self.revision;
        } else if constexpr(E == Event::UpdateVisible) {
          ++self.revision;
        } else if constexpr(E == Event::AckSync) {
          self.acked = in.sync_revision;
        } else if constexpr(E == Event::CloseScope) {
          self.live = 0;
          self.pending = 0;
          ++self.revision;
        }
        return true;
      }
    };
    using Hooks = jacquard::overload<Rules, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  using State = Machine::State;
  [[nodiscard]] bool stage() noexcept { return machine_.dispatch<Machine::Event::Stage>(Machine::Input{}); }
  [[nodiscard]] bool commit() noexcept { return machine_.dispatch<Machine::Event::Commit>(Machine::Input{}); }
  [[nodiscard]] bool discard() noexcept { return machine_.dispatch<Machine::Event::Discard>(Machine::Input{}); }
  [[nodiscard]] bool retire_result() noexcept { return machine_.dispatch<Machine::Event::RetireResult>(Machine::Input{}); }
  [[nodiscard]] bool update_visible() noexcept { return machine_.dispatch<Machine::Event::UpdateVisible>(Machine::Input{}); }
  [[nodiscard]] bool ack_sync(std::int64_t rev) noexcept { return machine_.dispatch<Machine::Event::AckSync>(Machine::Input{rev}); }
  [[nodiscard]] bool close_scope() noexcept { return machine_.dispatch<Machine::Event::CloseScope>(Machine::Input{}); }

  void restore_counts(std::int64_t revision, std::size_t pending_count, std::size_t live_count, bool closed) noexcept {
    machine_ = Machine{};
    if(closed) (void)machine_.dispatch<Machine::Event::CloseScope>(Machine::Input{});
    machine_.revision = revision;
    machine_.acked = -1;
    machine_.pending = closed ? 0 : pending_count;
    machine_.live = closed ? 0 : live_count;
  }

  void force_revision_bump(std::size_t new_pending, std::size_t new_live) noexcept {
    machine_.pending = new_pending;
    machine_.live = new_live;
    ++machine_.revision;
  }

  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] bool closed() const noexcept { return state() == State::Closed; }
  [[nodiscard]] std::int64_t revision() const noexcept { return machine_.revision; }
  [[nodiscard]] std::int64_t acked() const noexcept { return machine_.acked; }
  [[nodiscard]] std::size_t pending() const noexcept { return machine_.pending; }
  [[nodiscard]] std::size_t live() const noexcept { return machine_.live; }
  [[nodiscard]] bool dirty() const noexcept { return machine_.acked != machine_.revision; }
};
} // namespace pal::shell::domain
