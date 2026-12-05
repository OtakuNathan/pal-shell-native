#pragma once

#ifdef PAL_SHELL_GENERATED_CLOCK
#include "native/domain/session_result_gate.hpp"
namespace portal::pal_shell {
using EngineResultGate = ::pal::shell::domain::SessionResultGate;
}
#else
namespace portal::pal_shell {
// The pre-migration profile remains an explicit build-time behavior oracle.
// No runtime fallback or duplicate states are present in the generated profile.
class EngineResultGate final {
  bool exit_ = false, settled_ = false, flow_ = false, finished_ = false;

public:
  [[nodiscard]] bool exit_seen() const noexcept { return exit_; }
  [[nodiscard]] bool settled() const noexcept { return settled_; }
  [[nodiscard]] bool flow_done() const noexcept { return flow_; }
  [[nodiscard]] bool finished() const noexcept { return finished_; }
  [[nodiscard]] bool ready() const noexcept { return settled_ && flow_ && !finished_; }
  [[nodiscard]] bool observed_exit() noexcept {
    exit_ = true;
    return true;
  }
  [[nodiscard]] bool settled_after_reap(bool stdout_drained, bool stderr_drained) noexcept {
    if(!exit_ || !stdout_drained || !stderr_drained || settled_) return false;
    settled_ = true;
    return true;
  }
  [[nodiscard]] bool settled_spawn_failure() noexcept {
    settled_ = true;
    return true;
  }
  [[nodiscard]] bool flow_completed() noexcept {
    flow_ = true;
    return true;
  }
  [[nodiscard]] bool publish() noexcept {
    if(!ready()) return false;
    finished_ = true;
    return true;
  }
};
}
#endif
