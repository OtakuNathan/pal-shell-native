#pragma once
#include "native/contract/identity.hpp"
#define SM_DEF "native/domain/local_frame.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// One private local connection's outer framing. Portal remains the authority
// for typed method/schema decoding. IDs are strictly increasing, never reused.
class LocalFrame final {
  struct Machine : jacquard::ShellLocalFrame::Machine<Machine> {
    struct Rules {
      template<State F, Event E, State T> bool operator()(trans_t<F,E,T>, Machine&) const noexcept { return true; }
    };
    using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;
  contract::RequestId last_;
  std::uint32_t length_ = 0;
public:
  using State = Machine::State;
  static constexpr std::uint32_t limit = 1024 * 1024;
  State state() const noexcept { return machine_.state(); }
  contract::RequestId last() const noexcept { return last_; }
  std::uint32_t length() const noexcept { return length_; }
  bool header(std::uint32_t length) noexcept {
    if(state() != State::Header) return false;
    if(length < 8 || length > limit) { (void)machine_.dispatch<Machine::Event::Fail>(); return false; }
    length_ = length;
    return machine_.dispatch<Machine::Event::HeaderReady>();
  }
  bool complete(contract::RequestId id) noexcept {
    if(state() != State::Body) return false;
    if(id <= last_) { (void)machine_.dispatch<Machine::Event::Fail>(); return false; }
    last_ = id;
    return machine_.dispatch<Machine::Event::FrameReady>();
  }
  bool next() noexcept {
    if(!machine_.dispatch<Machine::Event::Next>()) return false;
    length_ = 0;
    return true;
  }
};
}
