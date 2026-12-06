#pragma once
#define SM_DEF "native/domain/observation_work.inc"
#include "jacquard/machine.hpp"
namespace pal::shell::domain {
struct ObservationWork final : jacquard::ShellObservationWork::Machine<ObservationWork> {
  struct Rules {
    template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, ObservationWork&) const noexcept { return true; }
  };
  using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
};
static_assert(ObservationWork::validate_rulebook());
}
