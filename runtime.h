#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include "native/contract/engine_admission.hpp"
#include "native/contract/engine_lifecycle.hpp"

namespace portal::pal_shell {
using EngineAdmission = ::pal::shell::contract::EngineAdmission;
using id_t = std::uint64_t;
struct Event {
  id_t request = 0, session = 0, output = 0;
  std::string event_kind = "snapshot";
  id_t event_sequence = 0, watch_generation = 0, elapsed_ms = 0, remaining_ms = 0, wake_remaining_ms = 0;
  bool watching = true, has_deadline = false, has_wake = false;
  std::string status, error, stdout_path, stderr_path, stdout_bytes, stderr_bytes;
  // A passive output observation error, independent of the process result.
  std::string observation_error;
  std::optional<std::uint64_t> stdout_total{0}, stderr_total{0};
  int returncode = 0, signal = 0;
  bool has_returncode = false, tty = false, truncated = false, inline_output = false;
};

// The caller owns the engine; OS and session state belong to its reactor.
using EngineInitOutcome = ::pal::shell::contract::EngineInitOutcome;
using EngineInitFailure = ::pal::shell::contract::EngineInitFailure;
using EngineInitStage = ::pal::shell::contract::EngineInitStage;
using EngineBindOutcome = ::pal::shell::contract::EngineBindOutcome;
using EngineCloseOutcome = ::pal::shell::contract::EngineCloseOutcome;
class Engine {
public:
  explicit Engine(unsigned completed_capacity, id_t first_id = 0, id_t end_id = 0, std::string output_dir = {});
  ~Engine();
  using CreateOutcome = std::variant<std::unique_ptr<Engine>, EngineInitFailure>;
  [[nodiscard]] static CreateOutcome create(unsigned capacity, id_t first_id = 0, id_t end_id = 0, std::string output_dir = {});
  [[nodiscard]] EngineBindOutcome try_bind(std::function<void(const Event&)> notifier);
  [[nodiscard]] EngineCloseOutcome try_close();
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;
  void bind(std::function<void(const Event&)> notifier);
  void run(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit);
  void run_limited(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit,
                   id_t output_limit);
  // Trusted host entry points; call only after a single-request approval.
  void run_authorized(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit);
  void run_limited_authorized(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit,
                              id_t output_limit);
  void run_with_stdin(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit,
                      std::string stdin_text);
  void run_limited_with_stdin(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit,
                              id_t output_limit, std::string stdin_text);
  void run_authorized_with_stdin(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit,
                                 std::string stdin_text);
  void run_limited_authorized_with_stdin(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms,
                                         int inline_limit, id_t output_limit, std::string stdin_text);
  void read(id_t request, id_t session, int wait_ms);
  void watch(id_t request, id_t session, int wait_ms, int extend_by_ms);
  void extend(id_t request, id_t session, int extend_by_ms);
  void unwatch(id_t request, id_t session);
  void write(id_t request, id_t session, std::string input);
  void resize(id_t request, id_t session, int rows, int columns);
  void terminate(id_t request, id_t session);
  void release(id_t request, id_t session);
  void release_output(id_t request, id_t output);
  void read_output_chunk(id_t request, id_t output, bool error_stream, id_t offset, id_t length);
  void acknowledge(id_t request, id_t session, bool terminal);
  void cancel_request(id_t request, id_t target_request);
  // API 2 compatibility tokens; these do not grant exclusive write access.
  void acquire_write(id_t request);
  void release_write(id_t request, id_t lease);
  // Trusted service entry: allow_privilege requires prior host authorization,
  // just like the run_authorized compatibility methods.
  [[nodiscard]] EngineAdmission try_launch(id_t request, std::string shell, std::string command, std::string cwd,
      bool tty, int wait_ms, int timeout_ms, int inline_limit, id_t output_limit, bool allow_privilege,
      std::optional<std::string> stdin_text = std::nullopt);
  // Typed pre-submission admission; accepted work settles through Event.
  [[nodiscard]] EngineAdmission try_read(id_t request, id_t session, int wait_ms);
  [[nodiscard]] EngineAdmission try_watch(id_t request, id_t session, int wait_ms, int extend_by_ms);
  [[nodiscard]] EngineAdmission try_extend(id_t request, id_t session, int extend_by_ms);
  [[nodiscard]] EngineAdmission try_unwatch(id_t request, id_t session);
  [[nodiscard]] EngineAdmission try_write(id_t request, id_t session, std::string input);
  [[nodiscard]] EngineAdmission try_resize(id_t request, id_t session, int rows, int columns);
  [[nodiscard]] EngineAdmission try_terminate(id_t request, id_t session);
  [[nodiscard]] EngineAdmission try_release(id_t request, id_t session);
  [[nodiscard]] EngineAdmission try_release_output(id_t request, id_t output);
  [[nodiscard]] EngineAdmission try_read_output_chunk(id_t request, id_t output, bool error_stream, id_t offset, id_t length);
  [[nodiscard]] EngineAdmission try_acknowledge(id_t request, id_t session, bool terminal);
  [[nodiscard]] EngineAdmission try_cancel_request(id_t request, id_t target_request);
  // API 2 compatibility tokens; these do not grant exclusive write access.
  [[nodiscard]] EngineAdmission try_acquire_write(id_t request);
  [[nodiscard]] EngineAdmission try_release_write(id_t request, id_t lease);
  void close();
  int callback_errors() const;
  // Query the actual Engine image through Portal, independently of a build
  // cache or of the Python adapter's own compilation flags.
  [[nodiscard]] unsigned owner_version() const noexcept;

private:
  struct Uninitialized {};
  explicit Engine(Uninitialized) noexcept;
  EngineInitOutcome initialize(unsigned capacity, id_t first, id_t end, std::string directory);
  void launch(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit, id_t output_limit,
              bool allow_privilege, std::optional<std::string> stdin_text = std::nullopt);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}
