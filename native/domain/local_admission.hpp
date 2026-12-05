#pragma once
#include "native/contract/identity.hpp"
#define SM_DEF "native/domain/local_admission.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
using contract::RequestId;
using contract::SessionId;
using contract::LocalOutputId;

struct IdRange {
  std::uint64_t first;
  std::uint64_t end;
  [[nodiscard]] constexpr bool valid() const noexcept { return first > 0 && first < end; }
  [[nodiscard]] constexpr bool contains_or_none(std::uint64_t id) const noexcept { return !id || (first <= id && id < end); }
};
struct FrameFacts {
  RequestId request;
  SessionId session;
  LocalOutputId output;
  bool known_request;
};

// Detached admission guard, no connection or transport effects. A generation
// can only be replaced by a disjoint, later reserved range after closure.
class LocalAdmission final {
  struct Machine : jacquard::ShellLocalAdmission::Machine<Machine> {
    struct Replacement {
      IdRange range;
    };
    template <Event E> using payload_type = std::conditional_t<E == Event::Replace, Replacement, void>;
    IdRange range{};
    struct Rules {
      bool operator()(guard_t<State::Closed, Event::Replace, State::Open>, const Machine& self, Replacement value) const noexcept {
        return value.range.valid() && value.range.first >= self.range.end;
      }
      bool operator()(trans_t<State::Closed, Event::Replace, State::Open>, Machine& self, Replacement value) const noexcept {
        self.range = value.range;
        return true;
      }
      bool operator()(trans_t<State::Open, Event::Close, State::Closed>, Machine&) const noexcept { return true; }
    };
    using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  explicit LocalAdmission(IdRange initial) noexcept { machine_.range = initial; }
  [[nodiscard]] bool accepts(FrameFacts facts) const noexcept {
    auto range = machine_.range;
    return machine_.state() == Machine::State::Open && range.valid() && (!facts.request.present() || facts.known_request) &&
           range.contains_or_none(facts.session.value()) && range.contains_or_none(facts.output.value());
  }
  [[nodiscard]] bool close() noexcept { return machine_.dispatch<Machine::Event::Close>(); }
  [[nodiscard]] bool replace(IdRange range) noexcept { return machine_.dispatch<Machine::Event::Replace>(Machine::Replacement{range}); }
};
}
