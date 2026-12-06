#pragma once
#define SM_DEF "native/domain/pending_output.inc"
#include "jacquard/machine.hpp"
namespace pal::shell::domain {
struct PendingOutputPhase final : jacquard::ShellPendingOutput::Machine<PendingOutputPhase> {
  struct Rules {
    template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, PendingOutputPhase&) const noexcept { return true; }
  };
  using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
};
static_assert(PendingOutputPhase::validate_rulebook());
}
