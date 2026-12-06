#include "process_posix.h"
#include "native/io/posix_wait_status.hpp"
#include <system_error>
namespace portal::pal_shell {
// Compatibility API for callers outside the native outcome path.
Child spawn_child(const std::string& shell, const std::string& command, const std::string& cwd,
                  bool tty, int stdout_fd, int stderr_fd, bool capture, bool allow_privilege, int stdin_fd) {
  auto outcome = spawn_child_outcome(shell, command, cwd, tty, stdout_fd, stderr_fd, capture, allow_privilege, stdin_fd);
  if(auto failure = std::get_if<SpawnFailure>(&outcome)) {
    if(failure->handshake) throw std::system_error(failure->error, std::generic_category(), "shell spawn");
    throw std::system_error(failure->error, std::generic_category());
  }
  return std::get<Child>(outcome);
}

int reap_child(pid_t pid) {
  auto result = ::pal::shell::io::collect_wait_status(pid);
  if(auto failure = std::get_if<::pal::shell::io::WaitStatusFailure>(&result)) throw std::system_error(failure->error, std::generic_category(), "reap child");
  return std::get<::pal::shell::io::RawWaitStatus>(result).value;
}
}
