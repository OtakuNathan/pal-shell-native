#pragma once
#include <cstddef>
#define SM_DEF "native/domain/local_host_client.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// Owner-lane request admission, inflight tracking, and physical channel join
// for a Portal Typed RPC local host client. No raw references escape.
class LocalHostClientState final {
  struct Machine final : jacquard::ShellLocalHostClient::Machine<Machine> {
    struct Input {
      std::size_t limit = 0;
      std::size_t cleanup_limit = 0;
      bool channel_joined = false;
    };
    template <Event> using payload_type = Input;
    std::size_t awaiting = 0;
    std::size_t inflight = 0;
    struct Rules {
      template <State F, Event E, State T> bool operator()(guard_t<F, E, T>, const Machine& self, Input in) const noexcept {
        if constexpr(E == Event::Submit) {
          return self.awaiting < in.limit && self.inflight < in.limit;
        } else if constexpr(E == Event::SubmitCleanup) {
          return self.awaiting < in.cleanup_limit && self.inflight < in.cleanup_limit;
        } else if constexpr(E == Event::Admitted) {
          return self.awaiting > 0;
        } else if constexpr(E == Event::Rejected) {
          return self.awaiting > 0 && self.inflight > 0;
        } else if constexpr(E == Event::EventSettled) {
          return self.inflight > 0;
        } else if constexpr(E == Event::Join) {
          return in.channel_joined;
        } else {
          return true;
        }
      }
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine& self, Input) const noexcept {
        if constexpr(E == Event::Submit || E == Event::SubmitCleanup) {
          ++self.awaiting;
          ++self.inflight;
        } else if constexpr(E == Event::Admitted) {
          --self.awaiting;
        } else if constexpr(E == Event::Rejected) {
          --self.awaiting;
          --self.inflight;
        } else if constexpr(E == Event::EventSettled) {
          --self.inflight;
        } else if constexpr(E == Event::TransportLost || E == Event::Close) {
          self.awaiting = 0;
          self.inflight = 0;
        }
        return true;
      }
    };
    using Hooks = jacquard::overload<Rules, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;
  std::size_t limit_;
  std::size_t cleanup_limit_;

public:
  using State = Machine::State;
  static constexpr std::size_t default_limit = 128;
  static constexpr std::size_t default_cleanup_limit = 256;
  explicit LocalHostClientState(std::size_t limit = default_limit, std::size_t cleanup_limit = default_cleanup_limit) noexcept
      : limit_(limit), cleanup_limit_(cleanup_limit) {}

  [[nodiscard]] bool submit(bool cleanup) noexcept {
    const Machine::Input in{limit_, cleanup_limit_, false};
    return cleanup ? machine_.dispatch<Machine::Event::SubmitCleanup>(in) : machine_.dispatch<Machine::Event::Submit>(in);
  }
  [[nodiscard]] bool admitted() noexcept { return machine_.dispatch<Machine::Event::Admitted>(Machine::Input{}); }
  [[nodiscard]] bool rejected() noexcept { return machine_.dispatch<Machine::Event::Rejected>(Machine::Input{}); }
  [[nodiscard]] bool event_settled() noexcept { return machine_.dispatch<Machine::Event::EventSettled>(Machine::Input{}); }
  [[nodiscard]] bool transport_lost() noexcept { return machine_.dispatch<Machine::Event::TransportLost>(Machine::Input{}); }
  [[nodiscard]] bool close() noexcept { return machine_.dispatch<Machine::Event::Close>(Machine::Input{}); }
  [[nodiscard]] bool join(bool channel_joined) noexcept { return machine_.dispatch<Machine::Event::Join>(Machine::Input{0, 0, channel_joined}); }

  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] bool open() const noexcept { return state() == State::Open; }
  [[nodiscard]] bool closed() const noexcept { return state() == State::Closed; }
  [[nodiscard]] std::size_t awaiting() const noexcept { return machine_.awaiting; }
  [[nodiscard]] std::size_t inflight() const noexcept { return machine_.inflight; }
};
} // namespace pal::shell::domain
