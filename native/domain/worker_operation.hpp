#pragma once
#include <exception>
#define SM_DEF "native/domain/worker_operation.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// Preserve the existing Worker settlement contract: a completed receipt can
// be superseded (e.g. accepted shutdown later fails). Execution status inside
// a result is distinct from this journal state. This grants no authorization.
class WorkerOperation final {
  struct Machine : jacquard::ShellWorkerOperation::Machine<Machine> {
    struct Rules {
      template <State F, Event E, State T>
      bool operator()(trans_t<F, E, T>, Machine&) const noexcept { return true; }
    };
    using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;
public:
  using State = Machine::State;
  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] bool require_approval() noexcept { return machine_.dispatch<Machine::Event::RequireApproval>(); }
  [[nodiscard]] bool commit() noexcept { return machine_.dispatch<Machine::Event::Commit>(); }
  [[nodiscard]] bool settle(bool failed) noexcept {
    return failed ? machine_.dispatch<Machine::Event::Fail>() : machine_.dispatch<Machine::Event::Succeed>();
  }
  [[nodiscard]] bool forget_unsubmitted() noexcept { return machine_.dispatch<Machine::Event::Forget>(); }
  [[nodiscard]] bool replace_result() noexcept { return machine_.dispatch<Machine::Event::ReplaceResult>(); }
  [[nodiscard]] const char* wire_state() const noexcept {
    switch(state()) {
    case State::Pending: return "pending";
    case State::ApprovalRequired: return "approval_required";
    case State::Complete: return "complete";
    case State::Failed: return "failed";
    case State::Retired: return "retired";
    case State::COUNT: break;
    }
    std::terminate();
  }
};
}
