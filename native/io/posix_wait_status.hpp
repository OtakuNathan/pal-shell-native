#pragma once
#include "native/domain/process_observation.hpp"
#include <cerrno>
#include <sys/wait.h>
#include <variant>
#include <string>
#include <system_error>

namespace pal::shell::io {
// The raw wait status is evidence distinct from an errno failure.
struct RawWaitStatus {
  int value;
};
struct WaitStatusFailure {
  int error;
  std::string diagnostic() const {
    return "reap child: " + std::error_code(error, std::generic_category()).message();
  }
};
using WaitStatusOutcome = std::variant<RawWaitStatus, WaitStatusFailure>;

[[nodiscard]] inline WaitStatusOutcome collect_wait_status(pid_t pid) noexcept {
  int status = 0;
  pid_t result;
  do { result = waitpid(pid, &status, 0); } while(result < 0 && errno == EINTR);
  if(result < 0) return WaitStatusFailure{errno};
  return RawWaitStatus{status};
}

[[nodiscard]] inline std::optional<domain::ExitStatus> decode_exit_status(RawWaitStatus status) noexcept {
  if(WIFEXITED(status.value)) return domain::ExitStatus{WEXITSTATUS(status.value), 0};
  if(WIFSIGNALED(status.value)) {
    auto signal = WTERMSIG(status.value);
    return domain::ExitStatus{-signal, signal};
  }
  return std::nullopt;
}
}
