#pragma once
#include <cstdint>
#define SM_DEF "native/domain/snapshot_stream.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// Owner-lane streaming phase & file-descriptor closure gate for snapshot ingestion.
class SnapshotStreamLifecycle final {
  struct Machine final : jacquard::ShellSnapshotStream::Machine<Machine> {
    struct Input {
      bool fd_closed = true;
    };
    template <Event> using payload_type = Input;
    std::uint8_t stream = 0;
    struct Rules {
      template <State F, Event E, State T> bool operator()(guard_t<F, E, T>, const Machine& self, Input in) const noexcept {
        if constexpr(E == Event::FinishStream || E == Event::Fail) return in.fd_closed;
        else if constexpr(E == Event::NextStream) return self.stream == 0;
        else if constexpr(E == Event::Complete) return self.stream == 1;
        else return true;
      }
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine& self, Input) const noexcept {
        if constexpr(E == Event::NextStream) self.stream = 1;
        return true;
      }
    };
    using Hooks = jacquard::overload<Rules, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  using State = Machine::State;
  [[nodiscard]] bool emit_header() noexcept { return machine_.dispatch<Machine::Event::EmitHeader>(Machine::Input{}); }
  [[nodiscard]] bool emit_heading() noexcept { return machine_.dispatch<Machine::Event::EmitHeading>(Machine::Input{}); }
  [[nodiscard]] bool emit_body() noexcept { return machine_.dispatch<Machine::Event::EmitBody>(Machine::Input{}); }
  [[nodiscard]] bool finish_stream(bool fd_closed) noexcept { return machine_.dispatch<Machine::Event::FinishStream>(Machine::Input{fd_closed}); }
  [[nodiscard]] bool advance_after_tail() noexcept {
    return machine_.stream == 0 ? machine_.dispatch<Machine::Event::NextStream>(Machine::Input{})
                                : machine_.dispatch<Machine::Event::Complete>(Machine::Input{});
  }
  [[nodiscard]] bool fail(bool fd_closed) noexcept { return machine_.dispatch<Machine::Event::Fail>(Machine::Input{fd_closed}); }

  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] std::uint8_t stream() const noexcept { return machine_.stream; }
  [[nodiscard]] bool finished() const noexcept { return state() == State::Done || state() == State::Failed; }
};
} // namespace pal::shell::domain
