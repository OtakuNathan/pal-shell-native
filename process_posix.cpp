#include "process_posix.h"
#include "native/io/posix_wait_status.hpp"
#include <array>
#include <cstdint>
#include <memory>
#include <cerrno>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif

namespace portal::pal_shell {
namespace {
struct Fds {
  std::array<int, 10> values{{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1}};
  std::size_t count = 0;
  ~Fds() {
    for(int fd : values)
      if(fd >= 0) ::close(fd);
  }
  void keep(int fd) {
    for(auto& item : values)
      if(item == fd) item = -1;
  }
  int add(int fd) noexcept {
    values[count++] = fd;
    return fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ? errno : 0;
  }
  int pair(int first, int second) noexcept {
    values[count++] = first;
    values[count++] = second;
    if(fcntl(first, F_SETFD, FD_CLOEXEC) || fcntl(second, F_SETFD, FD_CLOEXEC)) return errno;
    return 0;
  }
  int pipe(int (&pair)[2]) noexcept {
    if(::pipe(pair)) return errno;
    return this->pair(pair[0], pair[1]);
  }
};
[[noreturn]] void fail_child(int error_fd) {
  int error = errno;
  // No Python, C++ allocation, locks, or logging in the post-fork child.
  while(::write(error_fd, &error, sizeof(error)) < 0 && errno == EINTR) {}
  _exit(127);
}
struct DescriptorList {
  struct Free { void operator()(int* p) const noexcept { std::free(p); } };
  std::unique_ptr<int, Free> values;
  std::size_t count = 0, capacity = 0;
  bool append(int fd) noexcept {
    if(count == capacity) {
      const auto next = capacity ? capacity * 2 : 32;
      if(next < capacity || next > SIZE_MAX / sizeof(int)) return false;
      auto* allocated = static_cast<int*>(std::realloc(values.get(), next * sizeof(int)));
      if(!allocated) return false;
      (void)values.release();
      values.reset(allocated);
      capacity = next;
    }
    values.get()[count++] = fd;
    return true;
  }
};
std::variant<DescriptorList, SpawnFailure> inherited_fds() {
  DIR* directory = opendir("/dev/fd");
  if(!directory) return SpawnFailure{errno};
  std::unique_ptr<DIR, decltype(&closedir)> owned(directory, &closedir);
  DescriptorList result;
  while(auto* entry = readdir(directory)) {
    char* end = nullptr;
    long fd = std::strtol(entry->d_name, &end, 10);
    if(end != entry->d_name && *end == '\0' && fd > 2)
      if(!result.append(static_cast<int>(fd))) return SpawnFailure{ENOMEM};
  }
  return result;
}
}

SpawnOutcome spawn_child_outcome(const std::string& shell, const std::string& command, const std::string& cwd, bool tty, int stdout_fd, int stderr_fd, bool capture,
                  bool allow_privilege, int stdin_fd) {
  Fds owned;
  int output[2] = {-1, stdout_fd}, exec_error[2];
  int errors[2] = {-1, stderr_fd};
  int input = -1;
  if(tty) {
    winsize size{};
    size.ws_row = 24;
    size.ws_col = 80;
    if(openpty(&output[0], &output[1], nullptr, nullptr, &size)) return SpawnFailure{errno};
    if(auto error = owned.pair(output[0], output[1])) return SpawnFailure{error};
    input = output[1];
  } else {
    input = stdin_fd;
    if(input < 0) {
      input = open("/dev/null", O_RDONLY | O_CLOEXEC);
      if(input < 0) return SpawnFailure{errno};
      if(auto error = owned.add(input)) return SpawnFailure{error};
    }
    if(capture) {
      if(auto error = owned.pipe(output)) return SpawnFailure{error};
      if(auto error = owned.pipe(errors)) return SpawnFailure{error};
    }
  }
  if(auto error = owned.pipe(exec_error)) return SpawnFailure{error};
  auto inherited = inherited_fds();
  if(auto failure = std::get_if<SpawnFailure>(&inherited)) return *failure;
  const auto& descriptors = std::get<DescriptorList>(inherited);
  const int* close_list = descriptors.values.get();
  const auto close_count = descriptors.count;
  const char* shell_path = shell.c_str();
  const char* directory = cwd.c_str();
  // Approved launchers must not execute an account's login startup scripts.
  char* const argv[] = {const_cast<char*>(shell_path), const_cast<char*>(allow_privilege ? "-c" : "-lc"), const_cast<char*>(command.c_str()), nullptr};
  const int error_output = tty ? output[1] : errors[1];
  pid_t pid = fork();
  if(pid < 0) return SpawnFailure{errno};
  if(pid == 0) {
#ifdef __linux__
    // Set this only in the child: the trusted parent must still be able to
    // launch the independently approved helper. Descendants cannot unset it.
    if(!allow_privilege && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) fail_child(exec_error[1]);
#endif
    sigset_t empty;
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, nullptr);
    for(int signo : {SIGCHLD, SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGPIPE, SIGALRM, SIGTSTP, SIGTTIN, SIGTTOU}) signal(signo, SIG_DFL);
    if(setsid() < 0) fail_child(exec_error[1]);
    if(dup2(input, 0) < 0 || dup2(output[1], 1) < 0 || dup2(error_output, 2) < 0) fail_child(exec_error[1]);
    if(tty && ioctl(0, TIOCSCTTY, 0) < 0) fail_child(exec_error[1]);
    if(*directory && chdir(directory) < 0) fail_child(exec_error[1]);
    for(std::size_t i = 0; i < close_count; ++i)
      if(close_list[i] != exec_error[1]) ::close(close_list[i]);
    execv(shell_path, argv);
    fail_child(exec_error[1]);
  }
  ::close(exec_error[1]);
  owned.keep(exec_error[1]);
  int error = 0;
  ssize_t received;
  do { received = ::read(exec_error[0], &error, sizeof(error)); } while(received < 0 && errno == EINTR);
  if(received != 0) {
    if(received < 0) {
      error = errno;
      kill(pid, SIGKILL);
    }
    while(waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    return SpawnFailure{error ? error : EIO, true};
  }
  if(output[0] >= 0) owned.keep(output[0]);
  if(errors[0] >= 0) owned.keep(errors[0]);
  return Child{pid, output[0], errors[0]};
}

int observe_exit(pid_t pid) {
  siginfo_t info{};
  int result;
  do { result = waitid(P_PID, pid, &info, WEXITED | WNOWAIT); } while(result < 0 && errno == EINTR);
  return result == 0 ? 0 : errno;
}
void signal_child(pid_t pid, int terminal, int signo) {
  if(pid <= 0) return;
  // The leader remains waitable, reserving its PID until the manager retires it.
  if(terminal >= 0) {
    const auto foreground = tcgetpgrp(terminal);
    if(foreground > 0 && foreground != pid && foreground != getpgrp()) kill(-foreground, signo);
  }
  kill(-pid, signo);
}
}
