// Test-only adapter to measure the actual POSIX launcher without Portal.
#include "process_posix.h"
#include <cstdio>
#include <exception>

extern "C" int benchmark_spawn(const char* shell, const char* command, const char* cwd,
                               int tty, int out, int err, int* master) noexcept {
    try {
        auto child = portal::pal_shell::spawn_child(shell, command, cwd, tty, out, err);
        *master = child.output;
        return child.pid;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "cold launch failed: %s\n", error.what());
        return -1;
    }
}
