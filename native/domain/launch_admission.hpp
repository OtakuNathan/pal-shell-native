#pragma once
#include <cstdint>
#include <string_view>

namespace pal::shell::domain {
enum class LaunchAdmission : std::uint8_t {
  accepted, privilege_pty_conflict, stdin_pty_conflict, output_budget, negative_timeout, embedded_nul, command_path
};
// Platform path interpretation belongs to the OS adapter. This reducer consumes
// its fact only after byte-level validation and never allocates or submits work.
constexpr LaunchAdmission admit_launch(std::string_view shell, std::string_view command,
                                       std::string_view cwd, bool tty, bool has_stdin,
                                       int wait_ms, int timeout_ms, int inline_limit,
                                       bool absolute_shell) noexcept {
  if(tty && has_stdin) return LaunchAdmission::stdin_pty_conflict;
  if(inline_limit < -1) return LaunchAdmission::output_budget;
  if(wait_ms < 0 || timeout_ms < 0) return LaunchAdmission::negative_timeout;
  if(shell.find('\0') != shell.npos || command.find('\0') != command.npos || cwd.find('\0') != cwd.npos)
    return LaunchAdmission::embedded_nul;
  if(shell.empty() || !absolute_shell || command.empty()) return LaunchAdmission::command_path;
  return LaunchAdmission::accepted;
}
constexpr std::string_view launch_diagnostic(LaunchAdmission result) noexcept {
  switch(result) {
  case LaunchAdmission::accepted: return {};
  case LaunchAdmission::privilege_pty_conflict: return "privilege_pty_unsupported: approved commands cannot open a PTY";
  case LaunchAdmission::stdin_pty_conflict: return "stdin_pty_conflict: stdin requires tty=false";
  case LaunchAdmission::output_budget: return "invalid output budget";
  case LaunchAdmission::negative_timeout: return "negative timeout";
  case LaunchAdmission::embedded_nul: return "NUL in command/path";
  case LaunchAdmission::command_path: return "absolute shell path and command required";
  }
  return "unrecognized launch admission outcome";
}
}
