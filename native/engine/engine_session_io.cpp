#include "native/engine/engine_impl.hpp"

namespace portal::pal_shell {

void Engine::Impl::cancel_timer(SessionView s, TimerKind kind) {
  for(auto* t = s->timers; t;) {
    auto* next = t->next;
    if(t->kind == kind) close_timer(t);
    t = next;
  }
}

::pal::shell::io::TimerCreateOutcome Engine::Impl::reset_deadline(SessionView s) {
  cancel_timer(s, TimerKind::deadline);
  const auto clock = now();
  const auto deadline = s->lifecycle.view().deadline;
  if(deadline) return timer(s, TimerKind::deadline, deadline > clock ? deadline - clock : 0);
  return std::nullopt;
}

void Engine::Impl::advance_observation(SessionView session) noexcept {
  auto next = ::pal::shell::domain::next_event_sequence(session->event_sequence);
  require_lifecycle_transition(next.has_value());
  session->event_sequence = *next;
}

Engine::Impl::Snapshot Engine::Impl::snapshot(SessionView s, RequestIdentity request, bool initial) {
  auto ro = s.read();
  Snapshot result;
  auto& event = result.event;
  event.request = request.value();
  event.session = initial && ro->result.finished() ? 0 : ro->id.value();
  event.tty = ro->tty;
  const auto clock = ro->result.finished() ? ro->finished_at.value() : now();
  event.event_sequence = ro->event_sequence.value();
  const auto lifecycle = ro->lifecycle.view();
  event.watch_generation = lifecycle.generation;
  event.watching = lifecycle.watching;
  event.elapsed_ms = clock - lifecycle.started;
  event.has_deadline = lifecycle.deadline != 0;
  event.remaining_ms = lifecycle.deadline > clock ? lifecycle.deadline - clock : 0;
  event.has_wake = lifecycle.wake != 0;
  event.wake_remaining_ms = lifecycle.wake > clock ? lifecycle.wake - clock : 0;
  event.truncated = ro->truncated;
  const auto state = ::pal::shell::domain::process_state({ro->result.finished(), !ro->error.empty(), ro->stop_cause});
  auto status = ::pal::shell::contract::process_state_name(state);
  require_lifecycle_transition(!status.empty());
  event.status = status;
  event.error = ro->error;
  event.output = ro->id.value();
  if(ro->files) {
    event.stdout_path = ro->files->stdout_path;
    event.stderr_path = ro->files->stderr_path;
    auto out_size = OutputFiles::size(ro->files->out);
    auto err_size = OutputFiles::size(ro->files->err);
    if(auto bytes = std::get_if<::pal::shell::contract::ByteCursor>(&out_size)) event.stdout_total = bytes->value();
    else {
      event.stdout_total.reset();
      event.observation_error =
          "stdout size observation: " + std::error_code(std::get<::pal::shell::io::OutputSizeFailure>(out_size).error, std::generic_category()).message();
    }
    if(auto bytes = std::get_if<::pal::shell::contract::ByteCursor>(&err_size)) event.stderr_total = bytes->value();
    else {
      event.stderr_total.reset();
      if(!event.observation_error.empty()) event.observation_error += "; ";
      event.observation_error +=
          "stderr size observation: " + std::error_code(std::get<::pal::shell::io::OutputSizeFailure>(err_size).error, std::generic_category()).message();
    }
    const auto limit = static_cast<std::uint64_t>(std::max(ro->inline_limit, 0));
    if(event.stdout_total && event.stderr_total &&
       (ro->inline_limit < 0 || (*event.stdout_total <= limit && *event.stderr_total <= limit - *event.stdout_total))) {
#ifdef PAL_SHELL_GENERATED_CLOCK
      if(!*event.stdout_total && !*event.stderr_total) event.inline_output = true;
      else {
        const auto duplicate = [&](bool error_stream, std::uint64_t length) -> std::optional<::pal::shell::io::InlineDescriptor> {
          if(!length) return ::pal::shell::io::InlineDescriptor{};
          ::pal::shell::io::InlineDuplicate opened = ::pal::shell::io::inline_length_valid(length)
                                                         ? ro->files->duplicate_reader(error_stream)
                                                         : ::pal::shell::io::InlineDuplicate{std::error_code(EOVERFLOW, std::generic_category())};
          if(auto failure = std::get_if<std::error_code>(&opened)) {
            event.observation_error = error_stream ? "stderr inline observation: " : "stdout inline observation: ";
            event.observation_error += failure->message();
            return std::nullopt;
          }
          return std::get<::pal::shell::io::InlineDescriptor>(std::move(opened));
        };
        if(auto out = duplicate(false, *event.stdout_total))
          if(auto err = duplicate(true, *event.stderr_total))
            result.read.emplace(::pal::shell::io::InlineSources{std::move(*out), std::move(*err), *event.stdout_total, *event.stderr_total});
      }
#else
      auto out = ro->files->read(false, *event.stdout_total);
      if(!out.complete()) {
        event.observation_error = "stdout inline observation: " + std::error_code(out.error, std::generic_category()).message();
      } else {
        auto err = ro->files->read(true, *event.stderr_total);
        if(!err.complete()) {
          event.observation_error = "stderr inline observation: " + std::error_code(err.error, std::generic_category()).message();
        } else {
          event.stdout_bytes = std::move(out.bytes);
          event.stderr_bytes = std::move(err.bytes);
          event.inline_output = true;
        }
      }
      // On read failure leave exact totals/paths and the process result
      // untouched. No partial read is published as complete inline data.
#endif
    }
  }
  if(ro->result.finished() && ro->exit_status) {
    event.has_returncode = true;
    event.returncode = ro->exit_status->returncode;
    event.signal = ro->exit_status->signal;
  }
  return result;
}

void Engine::Impl::close_poll(Poll* poll) {
  if(!poll) return;
#ifdef _WIN32
  uv_timer_stop(&poll->handle);
#else
  uv_poll_stop(&poll->handle);
#endif
  uv_close(reinterpret_cast<uv_handle_t*>(&poll->handle), [](uv_handle_t* handle) {
    auto* p = static_cast<Poll*>(handle->data);
    auto* owner = p->owner;
    const auto id = p->session_id;
    ::close(p->fd);
    delete p;
    owner->handle_closed(id);
  });
}

void Engine::Impl::close_timer(Timer* timer) {
  auto session = timer->owner->live_session(timer->session_id);
  auto** link = &session->timers;
  while(*link && *link != timer) link = &(*link)->next;
  require_lifecycle_transition(*link == timer);
  *link = timer->next;
  uv_timer_stop(&timer->handle);
  uv_close(reinterpret_cast<uv_handle_t*>(&timer->handle), [](uv_handle_t* handle) {
    auto* t = static_cast<Timer*>(handle->data);
    auto* owner = t->owner;
    const auto id = t->session_id;
    delete t;
    owner->handle_closed(id);
  });
}

::pal::shell::io::TimerCreateOutcome Engine::Impl::timer(SessionView s, TimerKind kind, id_t ms, RequestIdentity request, bool initial) {
  using ::pal::shell::io::TimerCreateFailure;
  using ::pal::shell::io::TimerCreateStage;
  auto* value = new(std::nothrow) Timer{{}, this, s->id, kind, request, initial, s->lifecycle.view().generation};
  if(!value) return TimerCreateFailure{TimerCreateStage::allocation, UV_ENOMEM};
  int code = uv_timer_init(&loop, &value->handle);
  if(code) {
    delete value;
    return TimerCreateFailure{TimerCreateStage::initialization, code};
  }
  value->handle.data = value;
  require_lifecycle_transition(s->lifetime.pin());
  auto** tail = &s->timers;
  while(*tail) tail = &(*tail)->next;
  *tail = value;
  uv_update_time(&loop);
  code = uv_timer_start(
      &value->handle,
      [](uv_timer_t* handle) {
        auto* t = static_cast<Timer*>(handle->data);
        auto* owner = t->owner;
        auto session = owner->live_session(t->session_id);
        const auto kind = t->kind;
        if(kind == TimerKind::wait) {
          if(t->initial) session->exposed = true;
          owner->emit(owner->snapshot(session.view(), t->request, t->initial));
        }
        if(kind == TimerKind::watch && !session->result.exit_seen() && session->lifecycle.fire(owner->now(), t->generation)) {
          advance_observation(session.view());
          auto event = owner->snapshot(session.view(), RequestIdentity{});
          event.event.event_kind = "wait_expired";
          owner->emit(std::move(event));
        }
        close_timer(t);
        if(kind == TimerKind::deadline && !session->result.settled()) {
          session->stop_cause = ::pal::shell::domain::first_stop_cause(session->stop_cause, StopCause::deadline);
          session->controller.cancel(true);
        } else if(kind == TimerKind::kill && !session->result.settled()) {
          signal_child(session->pid, session->tty && session->output ? session->output->fd : -1, SIGKILL);
        }
      },
      ms, 0);
  if(code) {
    close_timer(value);
    return TimerCreateFailure{TimerCreateStage::registration, code};
  }
  return std::nullopt;
}

void Engine::Impl::capture_output(SessionView s, std::span<const char> bytes, bool error_stream) {
  if(!s->error.empty()) return;
  const auto allowance = s->capture.plan(bytes.size());
  const auto receipt = s->files->append(bytes.first(static_cast<std::size_t>(allowance.writable)), error_stream);
  // A partial OS write is real output, not an uncommitted byte request.
  require_lifecycle_transition(s->capture.commit(allowance, receipt.written));
  if(!receipt.complete()) {
#ifdef _WIN32
    s->error = "output append failed";
#else
    s->error = "PTY output file: " + std::error_code(receipt.error, std::generic_category()).message();
#endif
    s->controller.cancel(true);
    return;
  }
  require_lifecycle_transition(receipt.written == allowance.writable);
  if(allowance.writable != allowance.requested) {
    s->truncated = true;
    s->error = s->capture.limited() ? "output_limit_exceeded: retained output is incomplete" : "output byte counter overflow";
    s->controller.cancel(true);
  }
}

#ifdef _WIN32
::pal::shell::io::PollArmOutcome Engine::Impl::arm(Poll* p) {
  const int code = uv_timer_start(
      &p->handle,
      [](uv_timer_t* h) {
        auto* p = static_cast<Poll*>(h->data);
        auto s = p->owner->live_session(p->session_id);
        bool eof = false;
        char bytes[8192];
        for(int i = 0; i < 32; ++i) {
          int count = read_child_pipe(p->fd, bytes, sizeof(bytes));
          if(count == -2) break;
          if(count <= 0) {
            if(count < 0) {
              s->error = "Windows output pipe failed";
              s->controller.cancel(true);
            }
            eof = true;
            break;
          }
          p->owner->capture_output(s.view(), std::span<const char>(bytes, static_cast<std::size_t>(count)), p->error);
        }
        if(eof) {
          if(p->error) close_poll(std::exchange(s->errors, nullptr));
          else close_poll(std::exchange(s->output, nullptr));
          s->owner->settle(s.view());
        }
      },
      0, 10);
  return ::pal::shell::io::poll_arm_outcome(code);
}

Engine::Impl::Poll* Engine::Impl::poll(SessionView s, int fd, bool error) {
  auto* value = new Poll{{}, this, s->id, fd, error};
  int code = uv_timer_init(&loop, &value->handle);
  if(code) {
    delete value;
    ::close(fd);
    throw std::runtime_error(uv_strerror(code));
  }
  value->handle.data = value;
  require_lifecycle_transition(s->lifetime.pin());
  try {
    if(auto failure = arm(value)) throw std::runtime_error(failure->diagnostic());
  } catch(...) {
    close_poll(value);
    throw;
  }
  return value;
}
#else
::pal::shell::io::PollArmOutcome Engine::Impl::arm(Poll* p) {
  int events = UV_READABLE;
  auto bound_session = live_session(p->session_id);
  if(!p->error && bound_session->tty && !bound_session->input.empty()) events |= UV_WRITABLE;
  int code = uv_poll_start(&p->handle, events, [](uv_poll_t* handle, int status, int events) {
    auto* poll = static_cast<Poll*>(handle->data);
    auto* owner = poll->owner;
    auto session = owner->live_session(poll->session_id);
    if((events & UV_WRITABLE) && !session->input.empty()) {
      ssize_t count = ::write(poll->fd, session->input.data(), session->input.size());
      if(count > 0) session->input.erase(0, static_cast<std::size_t>(count));
      else if(count < 0 && errno != EINTR && errno != EAGAIN) {
        session->error = "PTY input failed";
        session->input.clear();
        session->controller.cancel(true);
      }
    }
    bool eof = status < 0;
    if((events & UV_READABLE) || status < 0) {
      char bytes[8192];
      for(int round = 0; round < 32; ++round) {
        const auto count = ::read(poll->fd, bytes, sizeof(bytes));
        if(count > 0) {
          owner->capture_output(session.view(), std::span<const char>(bytes, static_cast<std::size_t>(count)), poll->error);
        } else if(count < 0 && errno == EINTR) continue;
        else {
          eof = count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK);
          break;
        }
      }
    }
    if(eof) {
      if(poll->error) close_poll(std::exchange(session->errors, nullptr));
      else close_poll(std::exchange(session->output, nullptr));
      owner->settle(session.view());
    } else if(auto failure = owner->arm(poll)) {
      // The callback must retire the failed watcher on its owning lane;
      // never propagate an OS registration failure through libuv's C ABI.
      owner->poll_arm_failed(session.view(), poll, *failure);
    }
  });
  return ::pal::shell::io::poll_arm_outcome(code);
}

Engine::Impl::PollOutcome Engine::Impl::poll(SessionView s, int fd, bool error) {
  using ::pal::shell::io::PollCreateFailure;
  using ::pal::shell::io::PollCreateStage;
  auto* value = new(std::nothrow) Poll{{}, this, s->id, fd, error};
  if(!value) {
    ::close(fd);
    return PollCreateFailure{PollCreateStage::allocation, UV_ENOMEM};
  }
  const int flags = fcntl(fd, F_GETFL);
  if(flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    const int code = errno;
    delete value;
    ::close(fd);
    return PollCreateFailure{PollCreateStage::nonblocking, code};
  }
  int code = uv_poll_init(&loop, &value->handle, fd);
  if(code) {
    delete value;
    ::close(fd);
    return PollCreateFailure{PollCreateStage::initialization, code};
  }
  value->handle.data = value;
  require_lifecycle_transition(s->lifetime.pin());
  if(auto failure = arm(value)) {
    close_poll(value);
    return PollCreateFailure{PollCreateStage::registration, failure->code};
  }
  return value;
}
#endif

void Engine::Impl::poll_arm_failed(SessionView s, Poll* poll, ::pal::shell::io::PollArmFailure failure) {
  s->error = failure.diagnostic();
  s->input.clear();
  if(poll->error) close_poll(std::exchange(s->errors, nullptr));
  else close_poll(std::exchange(s->output, nullptr));
  s->controller.cancel(true);
  settle(s);
}

std::optional<Engine::Impl::SpawnError> Engine::Impl::spawn(SessionView s) {
  auto output = OutputFiles::create(output_dir, s->inline_limit != 0);
  if(auto failure = std::get_if<::pal::shell::io::OutputCreateFailure>(&output)) return *failure;
  s->files = std::get<std::unique_ptr<OutputFiles>>(std::move(output));
  std::unique_ptr<InputFile> input;
  if(s->stdin_text) {
#ifdef _WIN32
    input = std::make_unique<InputFile>(*s->stdin_text);
#else
    auto prepared = InputFile::create(*s->stdin_text);
    if(auto failure = std::get_if<InputCreateFailure>(&prepared)) return *failure;
    input = std::get<std::unique_ptr<InputFile>>(std::move(prepared));
#endif
    s->stdin_text.reset();
  }
#ifdef _WIN32
  Child child =
      spawn_child(s->shell, s->command, s->cwd, s->tty, s->files->out, s->files->err, s->capture.limited(), s->allow_privilege, input ? input->fd() : -1);
#else
  auto outcome = spawn_child_outcome(s->shell, s->command, s->cwd, s->tty, s->files->out, s->files->err, s->capture.limited(), s->allow_privilege,
                                     input ? input->fd() : -1);
  if(auto failure = std::get_if<SpawnFailure>(&outcome)) return *failure;
  Child child = std::get<Child>(outcome);
#endif
  s->pid = child.pid;
  auto rollback = [&]() -> std::optional<SpawnError> {
    if(s->pid <= 0) return std::nullopt;
    signal_child(s->pid, s->tty && s->output ? s->output->fd : -1, SIGKILL);
    // Release every acquired descriptor/handle even if wait status is unavailable.
    if(child.output >= 0) ::close(std::exchange(child.output, -1));
    if(child.error >= 0) ::close(std::exchange(child.error, -1));
    close_poll(std::exchange(s->output, nullptr));
    close_poll(std::exchange(s->errors, nullptr));
    while(s->timers) close_timer(s->timers);
#ifdef _WIN32
    reap_child(std::exchange(s->pid, -1));
#else
    auto reaped = ::pal::shell::io::collect_wait_status(std::exchange(s->pid, -1));
    if(auto failure = std::get_if<::pal::shell::io::WaitStatusFailure>(&reaped)) return *failure;
#endif
    return std::nullopt;
  };
#ifndef _WIN32
  if(child.output >= 0) {
    auto acquired = poll(s, std::exchange(child.output, -1), false);
    if(auto failure = std::get_if<::pal::shell::io::PollCreateFailure>(&acquired)) {
      if(auto cleanup = rollback()) return cleanup;
      return *failure;
    }
    s->output = std::get<Poll*>(acquired);
  }
  if(child.error >= 0) {
    auto acquired = poll(s, std::exchange(child.error, -1), true);
    if(auto failure = std::get_if<::pal::shell::io::PollCreateFailure>(&acquired)) {
      if(auto cleanup = rollback()) return cleanup;
      return *failure;
    }
    s->errors = std::get<Poll*>(acquired);
  }
#endif
#if defined(__cpp_exceptions)
  try {
#endif
#ifdef _WIN32
    if(child.output >= 0) s->output = poll(s, std::exchange(child.output, -1), false);
    if(child.error >= 0) s->errors = poll(s, std::exchange(child.error, -1), true);
#endif
    if(auto failure = timer(s, TimerKind::wait, s->wait_ms, s->initial_request, true)) {
      if(auto cleanup = rollback()) return cleanup;
      return *failure;
    }
    // Process setup still has its existing rollback/exception boundary.
    auto clock_start = s->lifecycle.start(now(), s->timeout_ms);
    if(!clock_start.applied()) {
      if(auto cleanup = rollback()) return cleanup;
      return clock_start;
    }
    if(s->timeout_ms)
      if(auto failure = timer(s, TimerKind::deadline, s->timeout_ms)) {
        if(auto cleanup = rollback()) return cleanup;
        return *failure;
      }
    s->wait_job = WaitJob{this, s->id, s->pid};
    auto thread_failure = s->waiter.start(
        [](void* state) {
          // Immutable dispatch values live in the retained registry entry until
          // physical join. The waiter never accesses mutable Session state.
          const auto job = *static_cast<const WaitJob*>(state);
          auto* owner = job.owner;
          const auto id = job.id;
          const auto pid = job.pid;
          const int error = observe_exit(pid);
          owner->executor->dispatch(ff::task_wrapper_sbo([owner, id, error]() noexcept {
            auto s = owner->live_session(id);
            s->waiter.join();
            if(error) s->error = "waitid failed: " + std::to_string(error);
            require_lifecycle_transition(s->result.observed_exit());
            signal_child(s->pid, s->tty && s->output ? s->output->fd : -1, SIGKILL);
            owner->settle(s.view());
          }));
        },
        &s->wait_job);
    if(thread_failure) {
      if(auto cleanup = rollback()) return cleanup;
      return *thread_failure;
    }
#if defined(__cpp_exceptions)
  } catch(...) {
    if(auto cleanup = rollback()) return cleanup;
    throw;
  }
#endif
  return std::nullopt;
}

void Engine::Impl::request_stop(SessionView s) noexcept {
  if(s->result.settled()) return;
  require_lifecycle_transition(s->lifecycle.stop().applied());
  cancel_timer(s, TimerKind::watch);
  s->stop_cause = ::pal::shell::domain::first_stop_cause(s->stop_cause, StopCause::cancelled);
  signal_child(s->pid, s->tty && s->output ? s->output->fd : -1, SIGTERM);
  if(timer(s, TimerKind::kill, 1000)) signal_child(s->pid, s->tty && s->output ? s->output->fd : -1, SIGKILL);
}

void Engine::Impl::settle(SessionView s) {
  if(s->result.settled() || !s->result.exit_seen() || s->output || s->errors) return;
#ifdef _WIN32
  // Legacy Windows OS boundary, pending separate platform verification.
  try {
    s->exit_status = ExitStatus{reap_child(s->pid), 0};
  } catch(const std::exception& e) { s->error = e.what(); }
#else
  auto result = ::pal::shell::io::collect_wait_status(s->pid);
  if(auto failure = std::get_if<::pal::shell::io::WaitStatusFailure>(&result)) {
    s->error = "reap child: " + std::error_code(failure->error, std::generic_category()).message();
  } else {
    s->exit_status = ::pal::shell::io::decode_exit_status(std::get<::pal::shell::io::RawWaitStatus>(result));
    if(!s->exit_status) s->error = "reap child: terminal exit status unavailable";
  }
#endif
  require_lifecycle_transition(s->result.settled_after_reap(!s->output, !s->errors));
  auto* awaitable = std::exchange(s->awaitable, nullptr);
  if(awaitable) {
    awaitable->resume(Result(ff::value_tag, s->exit_status));
    awaitable->release();
  }
  complete(s);
}

void Engine::Impl::complete(SessionView s) noexcept {
  if(!s->result.ready()) return;
  require_lifecycle_transition(s->result.publish());
  s->finished_at = ::pal::shell::contract::MonotonicTime{now()};
  require_lifecycle_transition(s->lifecycle.stop().applied());
  advance_observation(s);
  if(!s->lifecycle.view().watching) s->result_delivered = true;
  bool initial_delivered = s->exposed;
  while(auto* t = s->timers) {
    if(t->kind == TimerKind::wait) {
      emit(snapshot(s, t->request, t->initial));
      if(t->initial) initial_delivered = true;
    }
    close_timer(t);
  }
  if(!initial_delivered) emit(snapshot(s, s->initial_request, true));
  if(s->exposed) {
    auto event = snapshot(s, RequestIdentity{});
    event.event.event_kind = "terminal";
    emit(std::move(event));
  }
  completed.push_back(s->id);
  maybe_shutdown();
}

void Engine::Impl::begin(std::unique_ptr<Session> s) {
  require_owner_lane();
  // Every live process reserves a result slot before spawning. Otherwise
  // concurrent completions could overrun the retained-result capacity.
  while(sessions.size() >= completed_capacity) {
    auto item = completed.begin();
    ::pal::shell::io::OutputReleaseResult cleanup_failure;
    for(; item != completed.end(); ++item) {
      auto candidate = live_session(*item);
      if(!candidate->result_delivered) continue;
      cleanup_failure = release_files(candidate.view());
      if(!cleanup_failure) break;
    }
    if(item == completed.end()) {
      if(cleanup_failure) fail(s->initial_request.value(), "result_capacity: " + cleanup_failure->diagnostic());
      else reject(s->initial_request, LocalStateRejection::result_capacity);
      return;
    }
    retire_session(*item);
    completed.erase(item);
  }
  const SessionJob job{this, s->id};
  // Registry ownership lasts through FlowComplete; FF resets its cancel
  // handler before calling Receiver. Continuations only borrow this owner.
  ff::flow_runner<Blueprint, Receiver, ff::flow_controller*, BlueprintView> runner(ff::runner_impl::borrow_blueprint(&*blueprint), &s->controller,
                                                                                   Receiver{job});
  require_lifecycle_transition(sessions.try_emplace(job.id, std::move(s)).second);
  require_lifecycle_transition(runner(job));
}
} // namespace portal::pal_shell
