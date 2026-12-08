#include "native/engine/engine_impl.hpp"
#ifdef _WIN32
#include <filesystem>
#endif

namespace portal::pal_shell {

unsigned Engine::owner_version() const noexcept {
#ifdef PAL_SHELL_GENERATED_CLOCK
  return 1;
#else
  return 0;
#endif
}

Engine::Engine(Uninitialized) noexcept {}

EngineInitOutcome Engine::initialize(unsigned capacity, id_t first, id_t end, std::string directory) {
  if(capacity < 1 || capacity > 32) return EngineInitFailure{EngineInitStage::invalid_capacity};
  auto owner = std::unique_ptr<Impl>(new(std::nothrow) Impl(capacity, first, end, std::move(directory)));
  if(!owner) return EngineInitFailure{EngineInitStage::allocation};
  if(auto failure = owner->initialize()) return failure;
  impl_ = std::move(owner);
  return std::nullopt;
}

Engine::CreateOutcome Engine::create(unsigned capacity, id_t first, id_t end, std::string directory) {
  auto owner = std::unique_ptr<Engine>(new(std::nothrow) Engine(Uninitialized{}));
  if(!owner) return EngineInitFailure{EngineInitStage::allocation};
  if(auto failure = owner->initialize(capacity, first, end, std::move(directory))) return *failure;
  return owner;
}

Engine::~Engine() = default;

EngineBindOutcome Engine::try_bind(std::function<void(const Event&)> notifier) {
#ifdef PAL_SHELL_GENERATED_CLOCK
  if(!impl_->ingress.begin_bind()) return EngineBindOutcome::unavailable;
  const bool ready = static_cast<bool>(notifier);
  impl_->notifier = std::move(notifier);
  Impl::require_lifecycle_transition(impl_->ingress.finish_bind(ready));
#else
  std::lock_guard<std::mutex> lock(impl_->ingress);
  if(impl_->closed || impl_->notifier) return EngineBindOutcome::unavailable;
  impl_->notifier = std::move(notifier);
#endif
  return EngineBindOutcome::bound;
}

EngineAdmission Engine::try_launch(id_t request, std::string shell, std::string command, std::string cwd, bool tty, int wait_ms, int timeout_ms,
                                   int inline_limit, id_t output_limit, bool allow_privilege, std::optional<std::string> stdin_text) {
  using namespace ::pal::shell::domain;
  if(allow_privilege && tty && !stdin_text) return LaunchAdmission::privilege_pty_conflict;
  // Validate bytes before the Windows path adapter can allocate or decode them.
  auto admission = admit_launch(shell, command, cwd, tty, stdin_text.has_value(), wait_ms, timeout_ms, inline_limit, true);
  if(admission == LaunchAdmission::accepted) {
#ifdef _WIN32
    const bool absolute = std::filesystem::u8path(shell).is_absolute();
#else
    const bool absolute = shell.front() == '/';
#endif
    admission = admit_launch(shell, command, cwd, tty, stdin_text.has_value(), wait_ms, timeout_ms, inline_limit, absolute);
  }
  if(admission != LaunchAdmission::accepted) return admission;
  auto allocated = impl_->allocate_id();
  if(!allocated) return ::pal::shell::contract::LaunchResourceFailure::identity_exhausted;
  auto session =
      std::unique_ptr<Impl::Session>(new(std::nothrow) Impl::Session(impl_.get(), SessionIdentity{*allocated}, RequestIdentity{request}, output_limit));
  if(!session) return ::pal::shell::contract::LaunchResourceFailure::allocation;
  session->shell = std::move(shell);
  session->command = std::move(command);
  session->cwd = std::move(cwd);
  session->inline_limit = inline_limit;
  session->allow_privilege = allow_privilege;
  session->stdin_text = std::move(stdin_text);
  session->tty = tty;
  session->wait_ms = wait_ms;
  session->timeout_ms = timeout_ms;
  return impl_->post(request, [owner = impl_.get(), session = std::move(session)]() mutable {
    // Owning transfer to the reactor; the registry owns the sole Session.
    owner->begin(std::move(session));
  });
}

EngineAdmission Engine::try_read(id_t request, id_t id, int wait_ms) {
  if(wait_ms < 0) return ::pal::shell::contract::ControlInputFailure::read_wait;
  return impl_->post(request, [=, this] {
    auto session = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!session) return;
    if(session->result.finished()) impl_->emit(impl_->snapshot(session.view(), RequestIdentity{request}));
    else if(auto failure = impl_->timer(session.view(), Impl::TimerKind::wait, wait_ms, RequestIdentity{request})) impl_->fail(request, failure->diagnostic());
  });
}

EngineAdmission Engine::try_watch(id_t request, id_t id, int wait_ms, int extend_by_ms) {
  if(wait_ms <= 0 || wait_ms > 300000 || extend_by_ms < 0) return ::pal::shell::contract::ControlInputFailure::watch_budget;
  return impl_->post(request, [=, this] {
    auto s = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!s) return;
    if(s->result.exit_seen()) return impl_->reject(RequestIdentity{request}, LocalStateRejection::process_exited);
    auto clock_result = s->lifecycle.watch(impl_->now(), wait_ms, extend_by_ms);
    if(!clock_result.applied()) {
      impl_->fail(request, std::string(clock_result.diagnostic()));
      return;
    }
    impl_->cancel_timer(s.view(), Impl::TimerKind::watch);
    if(extend_by_ms)
      if(auto failure = impl_->reset_deadline(s.view())) {
        impl_->request_stop(s.view());
        impl_->fail(request, failure->diagnostic());
        return;
      }
    if(auto failure = impl_->timer(s.view(), Impl::TimerKind::watch, wait_ms)) {
      Impl::require_lifecycle_transition(s->lifecycle.unwatch().applied());
      impl_->fail(request, failure->diagnostic());
      return;
    }
    impl_->emit(impl_->snapshot(s.view(), RequestIdentity{request}));
  });
}

EngineAdmission Engine::try_extend(id_t request, id_t id, int extend_by_ms) {
  if(extend_by_ms <= 0) return ::pal::shell::contract::ControlInputFailure::extension;
  return impl_->post(request, [=, this] {
    auto s = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!s) return;
    if(s->result.exit_seen()) return impl_->reject(RequestIdentity{request}, LocalStateRejection::process_exited);
    auto clock_result = s->lifecycle.extend(impl_->now(), extend_by_ms);
    if(!clock_result.applied()) {
      impl_->fail(request, std::string(clock_result.diagnostic()));
      return;
    }
    if(auto failure = impl_->reset_deadline(s.view())) {
      impl_->request_stop(s.view());
      impl_->fail(request, failure->diagnostic());
      return;
    }
    impl_->emit(impl_->snapshot(s.view(), RequestIdentity{request}));
  });
}

EngineAdmission Engine::try_unwatch(id_t request, id_t id) {
  return impl_->post(request, [=, this] {
    auto s = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!s) return;
    auto clock_result = s->lifecycle.unwatch();
    if(!clock_result.applied()) {
      impl_->fail(request, std::string(clock_result.diagnostic()));
      return;
    }
    impl_->cancel_timer(s.view(), Impl::TimerKind::watch);
    if(s->result.finished()) s->result_delivered = true;
    impl_->emit(impl_->snapshot(s.view(), RequestIdentity{request}));
  });
}

EngineAdmission Engine::try_write(id_t request, id_t id, std::string input) {
  return impl_->post(request, [this, request, id, input = std::move(input)] {
    auto session = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!session) return;
    if(!session->tty || !session->output || session->result.exit_seen() || session->stop_cause != StopCause::none)
      return impl_->reject(RequestIdentity{request}, LocalStateRejection::stdin_closed);
    if(session->input.size() + input.size() > 65536) return impl_->reject(RequestIdentity{request}, LocalStateRejection::input_buffer_full);
    session->input += input;
    if(auto failure = impl_->arm(session->output)) {
      impl_->poll_arm_failed(session.view(), session->output, *failure);
      impl_->fail(request, failure->diagnostic());
      return;
    }
    auto event = impl_->snapshot(session.view(), RequestIdentity{request});
    event.event.status = control_status_name(ControlStatus::input_accepted);
    impl_->emit(std::move(event));
  });
}

EngineAdmission Engine::try_resize(id_t request, id_t id, int rows, int columns) {
  if(rows < 1 || columns < 1 || rows > 65535 || columns > 65535) return ::pal::shell::contract::ControlInputFailure::terminal_size;
  return impl_->post(request, [=, this] {
    auto session = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!session) return;
    if(!session->tty || !session->output || session->result.exit_seen()) return impl_->reject(RequestIdentity{request}, LocalStateRejection::no_live_pty);
#ifdef _WIN32
    return impl_->reject(RequestIdentity{request}, LocalStateRejection::pty_unsupported);
#else
    winsize size{};
    size.ws_row = rows;
    size.ws_col = columns;
    if(ioctl(session->output->fd, TIOCSWINSZ, &size)) return impl_->reject(RequestIdentity{request}, LocalStateRejection::resize_failed);
#endif
    impl_->emit(impl_->snapshot(session.view(), RequestIdentity{request}));
  });
}

EngineAdmission Engine::try_terminate(id_t request, id_t id) {
  return impl_->post(request, [=, this] {
    auto session = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!session) return;
    if(!session->result.finished()) session->controller.cancel(true);
    impl_->emit(impl_->snapshot(session.view(), RequestIdentity{request}));
  });
}

EngineAdmission Engine::try_release(id_t request, id_t id) {
  return impl_->post(request, [=, this] {
    auto session = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id}, Impl::LookupIntent::cleanup_retry);
    if(!session) return;
    if(!session->result.finished()) return impl_->reject(RequestIdentity{request}, LocalStateRejection::session_running);
    if(auto failure = impl_->release_files(session.view())) {
      impl_->fail(request, failure->diagnostic());
      return;
    }
    impl_->retire_session(SessionIdentity{id});
    auto& done = impl_->completed;
    done.erase(std::remove(done.begin(), done.end(), SessionIdentity{id}), done.end());
    Event event;
    event.request = request;
    event.session = id;
    event.status = control_status_name(ControlStatus::released);
    impl_->emit(std::move(event));
  });
}

EngineAdmission Engine::try_release_output(id_t request, id_t id) {
  return impl_->post(request, [=, this] {
    // The current local output allocation is deliberately the same numeric
    // allocation as its session. Convert only at this existing owner map.
    const OutputIdentity output{id};
    const SessionIdentity session_id{output.value()};
    auto found = impl_->sessions.find(session_id);
    // Handoff acknowledgement can be retried after the first reply is lost.
    if(found != impl_->sessions.end()) {
      auto session = impl_->live_session(session_id);
      if(!session->result.finished()) return impl_->reject(RequestIdentity{request}, LocalStateRejection::output_writing);
      if(auto failure = impl_->release_files(session.view())) {
        impl_->fail(request, failure->diagnostic());
        return;
      }
      impl_->retire_session(session_id);
    }
    auto& done = impl_->completed;
    done.erase(std::remove(done.begin(), done.end(), session_id), done.end());
    Event event;
    event.request = request;
    event.status = control_status_name(ControlStatus::output_released);
    impl_->emit(std::move(event));
  });
}

EngineAdmission Engine::try_read_output_chunk(id_t request, id_t id, bool error_stream, id_t offset, id_t length) {
  // The remote v3 chunk bound is unchanged. An empty tail at EOF is valid.
  constexpr id_t maximum = 256 * 1024;
  if(length > maximum || offset > static_cast<id_t>(std::numeric_limits<std::int64_t>::max()) - length)
    return ::pal::shell::contract::ControlInputFailure::output_chunk_range;
  return impl_->post(request, [=, this] {
    const auto found = impl_->sessions.find(SessionIdentity{id});
    if(found == impl_->sessions.end() || found->second.read()->output_release.started() || !found->second.read()->files) {
      impl_->fail(request, "output_unavailable: retained output cannot currently be read");
      return;
    }
    // Copy an Engine-selected path. Callers cannot nominate a filesystem path
    // or acquire file-edit authority through this passive retained-output API.
    std::string path;
    {
      auto session = found->second.read();
      path = error_stream ? session->files->stderr_path : session->files->stdout_path;
    }
#ifdef PAL_SHELL_GENERATED_CLOCK
    // At most 32 * 256KiB byte buffers are admitted. A busy passive read can
    // be retried by the caller without changing any process/effect receipt.
    if(impl_->active_chunk_reads >= 32) {
      impl_->fail(request, "output_unavailable: retained output read capacity reached");
      return;
    }
    ::pal::shell::io::OutputChunkJob job{&impl_->loop, std::move(path), offset, static_cast<std::size_t>(length)};
    ++impl_->active_chunk_reads;
    auto runner =
        ff::make_fast_runner_view(*impl_->chunk_blueprint, Impl::ChunkReceiver{impl_.get(), RequestIdentity{request}, OutputIdentity{id}, error_stream});
    runner(std::move(job));
#else
    auto receipt = ::pal::shell::io::read_chunk_oracle(path, offset, static_cast<std::size_t>(length));
    if(receipt.error) impl_->fail(request, "output_unavailable: retained output cannot currently be read");
    else {
      Event event;
      event.request = request;
      event.output = id;
      event.status = control_status_name(ControlStatus::output_read);
      event.inline_output = true;
      (error_stream ? event.stderr_bytes : event.stdout_bytes) = std::move(receipt.bytes);
      impl_->emit(std::move(event));
    }
#endif
  });
}

EngineAdmission Engine::try_acknowledge(id_t request, id_t id, bool terminal) {
  return impl_->post(request, [=, this] {
    auto session = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!session) return;
    session->delivered = true;
    if(terminal && session->result.finished()) session->result_delivered = true;
    Event event;
    event.request = request;
    event.session = id;
    event.status = control_status_name(ControlStatus::acknowledged);
    impl_->emit(std::move(event));
  });
}

EngineAdmission Engine::try_cancel_request(id_t request, id_t target) {
  return impl_->post(request, [=, this] {
    for(auto id : impl_->live_ids()) {
      auto found = impl_->sessions.find(id);
      if(found == impl_->sessions.end()) continue;
      auto session = impl_->live_session(id);
      if(session->initial_request == RequestIdentity{target} && !session->delivered && !session->result.finished()) session->controller.cancel(true);
      for(auto* timer = session->timers; timer;) {
        auto* next = timer->next;
        if(timer->kind == Impl::TimerKind::wait && timer->request == RequestIdentity{target} && !timer->initial) {
          auto event = impl_->snapshot(session.view(), RequestIdentity{target});
          event.event.status = control_status_name(ControlStatus::wait_cancelled);
          impl_->emit(std::move(event));
          Impl::close_timer(timer);
        }
        timer = next;
      }
    }
    Event event;
    event.request = request;
    event.status = control_status_name(ControlStatus::cancel_requested);
    impl_->emit(std::move(event));
  });
}

EngineAdmission Engine::try_acquire_write(id_t request) {
  return impl_->post(request, [=, this] {
    // Keep API 2 lease tokens for existing callers without excluding other
    // tool calls or shell sessions. State changes stay on the reactor.
    auto allocated = impl_->allocate_id();
    if(!allocated) return impl_->reject(RequestIdentity{request}, LocalStateRejection::identity_exhausted);
    const WriteLeaseIdentity lease{*allocated};
    impl_->write_leases.insert(lease);
    Event event;
    event.request = request;
    event.session = lease.value();
    event.status = control_status_name(ControlStatus::write_acquired);
    impl_->emit(std::move(event));
  });
}

EngineAdmission Engine::try_release_write(id_t request, id_t lease) {
  return impl_->post(request, [=, this] {
    if(!impl_->write_leases.erase(WriteLeaseIdentity{lease})) return impl_->reject(RequestIdentity{request}, LocalStateRejection::invalid_write_lease);
    Event event;
    event.request = request;
    event.status = control_status_name(ControlStatus::write_released);
    impl_->emit(std::move(event));
  });
}

EngineCloseOutcome Engine::try_close() {
  if(Impl::delivering == impl_.get()) return EngineCloseOutcome::from_callback;
  impl_->shutdown();
  return EngineCloseOutcome::closed;
}

int Engine::callback_errors() const { return impl_->notification_errors.load(); }
} // namespace portal::pal_shell

const char* pal::shell::contract::EngineInitFailure::diagnostic() const noexcept {
  switch(stage) {
  case EngineInitStage::invalid_capacity:
    return "completed capacity must be 1..32";
  case EngineInitStage::allocation:
    return "std::bad_alloc";
  case EngineInitStage::loop:
    return "uv_loop_init failed";
  case EngineInitStage::thread:
  case EngineInitStage::executor:
    return uv_strerror(code);
  }
  std::terminate();
}
