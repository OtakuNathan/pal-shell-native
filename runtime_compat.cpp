#include "runtime.h"
#include <stdexcept>
#include <utility>
#include <new>
namespace portal::pal_shell {
namespace {
void check_admission(EngineAdmission outcome) {
  if(outcome.accepted()) return;
  if(auto resource = std::get_if<::pal::shell::contract::LaunchResourceFailure>(&outcome.result());
     resource && *resource == ::pal::shell::contract::LaunchResourceFailure::allocation) throw std::bad_alloc();
  if(outcome.invalid_argument()) throw std::invalid_argument(std::string(outcome.diagnostic()));
  throw std::runtime_error(std::string(outcome.diagnostic()));
}
}
void Engine::read(id_t request, id_t id, int wait_ms) { check_admission(try_read(request, id, wait_ms)); }
void Engine::watch(id_t request, id_t id, int wait_ms, int extend_by_ms) { check_admission(try_watch(request, id, wait_ms, extend_by_ms)); }
void Engine::extend(id_t request, id_t id, int extend_by_ms) { check_admission(try_extend(request, id, extend_by_ms)); }
void Engine::unwatch(id_t request, id_t id) { check_admission(try_unwatch(request, id)); }
void Engine::write(id_t request, id_t id, std::string input) { check_admission(try_write(request, id, std::move(input))); }
void Engine::resize(id_t request, id_t id, int rows, int columns) { check_admission(try_resize(request, id, rows, columns)); }
void Engine::terminate(id_t request, id_t id) { check_admission(try_terminate(request, id)); }
void Engine::release(id_t request, id_t id) { check_admission(try_release(request, id)); }
void Engine::release_output(id_t request, id_t id) { check_admission(try_release_output(request, id)); }
void Engine::read_output_chunk(id_t request, id_t id, bool error_stream, id_t offset, id_t length) {
  check_admission(try_read_output_chunk(request, id, error_stream, offset, length));
}
void Engine::acknowledge(id_t request, id_t id, bool terminal) { check_admission(try_acknowledge(request, id, terminal)); }
void Engine::cancel_request(id_t request, id_t target) { check_admission(try_cancel_request(request, target)); }
void Engine::acquire_write(id_t request) { check_admission(try_acquire_write(request)); }
void Engine::release_write(id_t request, id_t lease) { check_admission(try_release_write(request, lease)); }
void Engine::run(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit) {
  run_limited(request, std::move(shell), std::move(command), std::move(cwd), tty, wait_ms, timeout_ms, inline_limit, 0);
}
void Engine::run_limited(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit,
                         id_t output_limit) {
  launch(request, std::move(shell), std::move(command), std::move(cwd), tty, wait_ms, timeout_ms, inline_limit, output_limit, false);
}
void Engine::run_authorized(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit) {
  run_limited_authorized(request, std::move(shell), std::move(command), std::move(cwd), tty, wait_ms, timeout_ms, inline_limit, 0);
}
void Engine::run_limited_authorized(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms,
                                    int inline_limit, id_t output_limit) {
  if(tty) throw std::invalid_argument("privilege_pty_unsupported: approved commands cannot open a PTY");
  launch(request, std::move(shell), std::move(command), std::move(cwd), tty, wait_ms, timeout_ms, inline_limit, output_limit, true);
}
void Engine::run_with_stdin(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit,
                            std::string stdin_text) {
  launch(request, std::move(shell), std::move(command), std::move(cwd), tty, wait_ms, timeout_ms, inline_limit, 0, false, std::move(stdin_text));
}
void Engine::run_limited_with_stdin(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms,
                                    int inline_limit, id_t output_limit, std::string stdin_text) {
  launch(request, std::move(shell), std::move(command), std::move(cwd), tty, wait_ms, timeout_ms, inline_limit, output_limit, false, std::move(stdin_text));
}
void Engine::run_authorized_with_stdin(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms,
                                       int inline_limit, std::string stdin_text) {
  launch(request, std::move(shell), std::move(command), std::move(cwd), tty, wait_ms, timeout_ms, inline_limit, 0, true, std::move(stdin_text));
}
void Engine::run_limited_authorized_with_stdin(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms,
                                               int inline_limit, id_t output_limit, std::string stdin_text) {
  launch(request, std::move(shell), std::move(command), std::move(cwd), tty, wait_ms, timeout_ms, inline_limit, output_limit, true, std::move(stdin_text));
}
void Engine::launch(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms, int inline_limit,
                    id_t output_limit, bool allow_privilege, std::optional<std::string> stdin_text) {
  check_admission(try_launch(request, std::move(shell), std::move(command), std::move(cwd), tty,
                            wait_ms, timeout_ms, inline_limit, output_limit, allow_privilege, std::move(stdin_text)));
}
Engine::Engine(unsigned capacity, id_t first, id_t end, std::string directory) : Engine(Uninitialized{}) {
  if(auto failure = initialize(capacity, first, end, std::move(directory))) {
    switch(failure->stage) {
    case EngineInitStage::invalid_capacity: throw std::invalid_argument(failure->diagnostic());
    case EngineInitStage::allocation: throw std::bad_alloc();
    case EngineInitStage::loop: throw std::runtime_error(failure->diagnostic());
    case EngineInitStage::thread:
    case EngineInitStage::executor: throw std::runtime_error(failure->diagnostic());
    }
  }
}
void Engine::bind(std::function<void(const Event&)> notifier) {
  if(try_bind(std::move(notifier)) == EngineBindOutcome::unavailable)
    throw std::runtime_error("callback already bound or runtime closed");
}
void Engine::close() {
  if(try_close() == EngineCloseOutcome::from_callback)
    throw std::runtime_error("close must be scheduled on the host thread, outside the native callback");
}
}
