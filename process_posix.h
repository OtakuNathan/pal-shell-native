#pragma once
#include <string>
#include <variant>
#include <system_error>
#ifdef _WIN32
#include <cstddef>
using pid_t = int;
#else
#include <sys/types.h>
#endif

namespace portal::pal_shell {
struct Child {
    pid_t pid = -1;
    int output = -1, error = -1;
};
// The caller keeps the leader unreaped until all signalling is finished.
Child spawn_child(const std::string& shell, const std::string& command,
                  const std::string& cwd, bool tty, int stdout_fd, int stderr_fd,
                  bool capture = false, bool allow_privilege = false, int stdin_fd = -1);
#ifndef _WIN32
struct SpawnFailure {
    int error;
    bool handshake = false;
    std::string diagnostic() const {
        auto text = std::error_code(error, std::generic_category()).message();
        return handshake ? "shell spawn: " + text : text;
    }
};
using SpawnOutcome = std::variant<Child, SpawnFailure>;
SpawnOutcome spawn_child_outcome(const std::string& shell, const std::string& command,
                  const std::string& cwd, bool tty, int stdout_fd, int stderr_fd,
                  bool capture = false, bool allow_privilege = false, int stdin_fd = -1);
#endif
#ifdef _WIN32
int read_child_pipe(int fd, char* bytes, std::size_t size);
#endif
int observe_exit(pid_t pid); // waitid(WNOWAIT), no global SIGCHLD handler.
int reap_child(pid_t pid);
void signal_child(pid_t pid, int terminal, int signal);
}
