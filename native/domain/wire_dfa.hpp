#pragma once
#include <cstddef>
#include <cstdint>
#define SM_DEF "native/domain/wire_dfa.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// Jacquard-generated streaming protocol DFA for peer wire validation.
// Enforces handshake order (AwaitHello -> AwaitAuth -> Multiplexed), bounded
// frame sizes, strict monotonic request IDs, and fail-closed rejection.
class WireDfa final {
public:
  static constexpr std::size_t default_max_frame = 1024u * 1024u;

private:
  struct Machine final : jacquard::ShellWireDfa::Machine<Machine> {
    std::uint64_t last_request_id = 0;
    std::uint64_t pending_id = 0;
    std::size_t pending_size = 0;
    std::size_t max_frame = default_max_frame;
    struct Rules {
      template <State F, Event E, State T> bool operator()(guard_t<F, E, T>, const Machine& self) const noexcept {
        if constexpr(E == Event::Request) {
          return self.pending_id > self.last_request_id && self.pending_size > 0 && self.pending_size <= self.max_frame;
        } else if constexpr(E == Event::Response) {
          return self.pending_id > 0 && self.pending_size > 0 && self.pending_size <= self.max_frame;
        } else if constexpr(E == Event::Push) {
          return self.pending_id == 0 && self.pending_size > 0 && self.pending_size <= self.max_frame;
        } else {
          return true;
        }
      }
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine& self) const noexcept {
        if constexpr(E == Event::Request) self.last_request_id = self.pending_id;
        return true;
      }
    };
    using Hooks = jacquard::overload<Rules, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  using State = Machine::State;
  explicit WireDfa(std::size_t max_frame = default_max_frame) noexcept { machine_.max_frame = max_frame; }

  [[nodiscard]] bool on_grant(std::size_t size) noexcept {
    if(size > 0 && size <= machine_.max_frame && machine_.dispatch<Machine::Event::ConsumeGrant>()) return true;
    (void)machine_.dispatch<Machine::Event::Malformed>();
    return false;
  }

  [[nodiscard]] bool on_hello(std::size_t size) noexcept {
    if(size == 0 || size > machine_.max_frame) {
      (void)machine_.dispatch<Machine::Event::Malformed>();
      return false;
    }
    if(machine_.dispatch<Machine::Event::Hello>()) return true;
    (void)machine_.dispatch<Machine::Event::Malformed>();
    return false;
  }

  [[nodiscard]] bool on_auth(bool verified, std::size_t size) noexcept {
    if(size == 0 || size > machine_.max_frame) {
      (void)machine_.dispatch<Machine::Event::Malformed>();
      return false;
    }
    if(!verified) {
      (void)machine_.dispatch<Machine::Event::AuthFail>();
      return false;
    }
    if(machine_.dispatch<Machine::Event::AuthOk>()) return true;
    (void)machine_.dispatch<Machine::Event::Malformed>();
    return false;
  }

  [[nodiscard]] bool on_request(std::uint64_t id, std::size_t size) noexcept {
    machine_.pending_id = id;
    machine_.pending_size = size;
    if(machine_.dispatch<Machine::Event::Request>()) return true;
    (void)machine_.dispatch<Machine::Event::Malformed>();
    return false;
  }

  [[nodiscard]] bool on_response(std::uint64_t id, std::size_t size) noexcept {
    machine_.pending_id = id;
    machine_.pending_size = size;
    if(machine_.dispatch<Machine::Event::Response>()) return true;
    (void)machine_.dispatch<Machine::Event::Malformed>();
    return false;
  }

  [[nodiscard]] bool on_push(std::size_t size) noexcept {
    machine_.pending_id = 0;
    machine_.pending_size = size;
    if(machine_.dispatch<Machine::Event::Push>()) return true;
    (void)machine_.dispatch<Machine::Event::Malformed>();
    return false;
  }

  void reject() noexcept { (void)machine_.dispatch<Machine::Event::Malformed>(); }
  void close() noexcept { (void)machine_.dispatch<Machine::Event::Close>(); }

  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] std::uint64_t last_request_id() const noexcept { return machine_.last_request_id; }
  [[nodiscard]] bool multiplexed() const noexcept { return state() == State::Multiplexed; }
  [[nodiscard]] bool rejected() const noexcept { return state() == State::Rejected; }
  [[nodiscard]] bool closed() const noexcept { return state() == State::Closed; }
  [[nodiscard]] bool terminal() const noexcept { return rejected() || closed(); }
};
} // namespace pal::shell::domain
