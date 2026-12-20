#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace portal::pal_shell {
using id_t = std::uint64_t;
struct Event {
    id_t request = 0, session = 0, output = 0;
    std::string event_kind = "snapshot";
    id_t event_sequence = 0, watch_generation = 0, elapsed_ms = 0, remaining_ms = 0, wake_remaining_ms = 0;
    bool watching = true, has_deadline = false, has_wake = false;
    std::string status, error, stdout_path, stderr_path, stdout_bytes, stderr_bytes;
    std::uint64_t stdout_total = 0, stderr_total = 0;
    int returncode = 0, signal = 0;
    bool has_returncode = false, tty = false, truncated = false, inline_output = false;
};

// The caller owns the engine; OS and session state belong to its reactor.
class Engine {
public:
    static unsigned bash_mode(bool local);
    explicit Engine(unsigned completed_capacity, id_t first_id = 0, id_t end_id = 0,
                    std::string output_dir = {}, unsigned warm_bash = 0);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    void bind(std::function<void(const Event&)> notifier);
    void run(id_t request, std::string shell, std::string command, std::string cwd,
             bool tty, int wait_ms, int timeout_ms, int inline_limit);
    void run_limited(id_t request, std::string shell, std::string command, std::string cwd,
                     bool tty, int wait_ms, int timeout_ms, int inline_limit, id_t output_limit);
    // Trusted host entry points; call only after a single-request approval.
    void run_authorized(id_t request, std::string shell, std::string command, std::string cwd,
                        bool tty, int wait_ms, int timeout_ms, int inline_limit);
    void run_limited_authorized(id_t request, std::string shell, std::string command, std::string cwd,
                                bool tty, int wait_ms, int timeout_ms, int inline_limit, id_t output_limit);
    void run_with_stdin(id_t request, std::string shell, std::string command, std::string cwd,
                        bool tty, int wait_ms, int timeout_ms, int inline_limit, std::string stdin_text);
    void run_limited_with_stdin(id_t request, std::string shell, std::string command, std::string cwd,
                                bool tty, int wait_ms, int timeout_ms, int inline_limit, id_t output_limit, std::string stdin_text);
    void run_authorized_with_stdin(id_t request, std::string shell, std::string command, std::string cwd,
                                   bool tty, int wait_ms, int timeout_ms, int inline_limit, std::string stdin_text);
    void run_limited_authorized_with_stdin(id_t request, std::string shell, std::string command, std::string cwd,
                                           bool tty, int wait_ms, int timeout_ms, int inline_limit, id_t output_limit, std::string stdin_text);
    void read(id_t request, id_t session, int wait_ms);
    void watch(id_t request, id_t session, int wait_ms, int extend_by_ms);
    void extend(id_t request, id_t session, int extend_by_ms);
    void unwatch(id_t request, id_t session);
    void write(id_t request, id_t session, std::string input);
    void resize(id_t request, id_t session, int rows, int columns);
    void terminate(id_t request, id_t session);
    void release(id_t request, id_t session);
    void release_output(id_t request, id_t output);
    void acknowledge(id_t request, id_t session, bool terminal);
    void cancel_request(id_t request, id_t target_request);
    // API 2 compatibility tokens; these do not grant exclusive write access.
    void acquire_write(id_t request);
    void release_write(id_t request, id_t lease);
    void close();
    int callback_errors() const;
private:
    void launch(id_t request, std::string shell, std::string command, std::string cwd,
                bool tty, int wait_ms, int timeout_ms, int inline_limit,
                id_t output_limit, bool allow_privilege, std::optional<std::string> stdin_text = std::nullopt);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
