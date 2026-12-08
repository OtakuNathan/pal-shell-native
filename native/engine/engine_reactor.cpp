#include "native/engine/engine_impl.hpp"

namespace portal::pal_shell {
static ::pal::shell::domain::BoundedIdSource next_ids{1, std::numeric_limits<id_t>::max()};

thread_local Engine::Impl* Engine::Impl::delivering = nullptr;

int Engine::Impl::ProcessAwaitable::submit() noexcept {
  retain();
  auto session = job.owner->live_session(job.id);
  session->awaitable = this;
  std::optional<std::string> failure;
#if defined(__cpp_exceptions)
  try {
#endif
    if(auto output_failure = session->owner->spawn(session.view()))
      failure = std::visit([](const auto& error) { return std::string(error.diagnostic()); }, *output_failure);
#if defined(__cpp_exceptions)
  } catch(const std::exception& e) {
    // Remaining allocator/process/library exception boundary.
    failure = e.what();
  }
#endif
  if(failure) {
    session->error = std::move(*failure);
    session->awaitable = nullptr;
    require_lifecycle_transition(session->result.settled_spawn_failure());
    release();
    return -1;
  }
  return 0;
}

void Engine::Impl::ProcessAwaitable::cancel() noexcept {
  // Cancellation may arrive after the result has been retired. Its
  // exact old identity must not reacquire a new session.
  auto found = job.owner->sessions.find(job.id);
  if(found != job.owner->sessions.end()) {
    auto session = job.owner->live_session(job.id);
    job.owner->request_stop(session.view());
  }
}

void Engine::Impl::Receiver::emplace(Result&& result) noexcept {
  auto session = job.owner->live_session(job.id);
  if(result.has_error() && session->pid <= 0 && !session->result.settled()) {
    const auto code = result.error().code;
    if(code == ff::flow_error_code::cancel_hard || code == ff::flow_error_code::cancel_soft)
      session->stop_cause = ::pal::shell::domain::first_stop_cause(session->stop_cause, StopCause::cancelled);
    else session->error = ff::flow_error_code_message(code);
    require_lifecycle_transition(session->result.settled_spawn_failure());
  }
  require_lifecycle_transition(session->result.flow_completed());
  job.owner->complete(session.view());
}

#ifdef PAL_SHELL_GENERATED_CLOCK
void Engine::Impl::ChunkReceiver::emplace(value_type&& result) noexcept {
  require_lifecycle_transition(owner->active_chunk_reads > 0);
  --owner->active_chunk_reads;
  auto receipt = result.has_value() ? ::pal::shell::io::consume_output_chunk(std::move(result).value()) : ::pal::shell::io::OutputChunkReceipt{{}, UV_ENOMEM};
  if(receipt.error) owner->fail(request.value(), "output_unavailable: retained output cannot currently be read");
  else {
    Event event;
    event.request = request.value();
    event.output = output.value();
    event.status = control_status_name(ControlStatus::output_read);
    event.inline_output = true;
    (error_stream ? event.stderr_bytes : event.stdout_bytes) = std::move(receipt.bytes);
    owner->emit(std::move(event));
  }
  owner->maybe_shutdown();
}

void Engine::Impl::InlineReceiver::emplace(value_type&& result) noexcept { owner->inline_completed(std::move(result)); }
#endif

Engine::Impl::Impl(unsigned capacity, id_t first, id_t end, std::string directory) noexcept
    : completed_capacity(capacity), generation_ids(first, end), local_id_range(end != 0), output_dir(std::move(directory)) {}

Engine::Impl::~Impl() {
  if(reactor.joinable()) shutdown();
}

std::optional<id_t> Engine::Impl::allocate_id() noexcept { return local_id_range ? generation_ids.acquire() : next_ids.acquire(); }

void Engine::Impl::run_ready() noexcept {
  startup.ready.count_down();
  uv_run(&loop, UV_RUN_DEFAULT);
  executor = nullptr;
  require_lifecycle_transition(retired_sessions.empty());
}

Engine::Impl::StartupOutcome Engine::Impl::start_reactor() noexcept {
#ifndef NDEBUG
  reactor_identity = std::this_thread::get_id();
#endif
  if(int rc = uv_loop_init(&loop)) return LoopInitFailure{rc};
  ReactorLoop loop_owner{&loop};
  UvExecutor local(std::nothrow, &loop, executor_capacity);
  if(local.error()) return ExecutorInitFailure{local.error()};
  executor = &local;
  auto bp = ff::make_blueprint<SessionJob, FlowFailure>() | ff::via(executor) | ff::await<ProcessAwaitable>(executor) | ff::end();
  blueprint.emplace(std::move(bp));
#ifdef PAL_SHELL_GENERATED_CLOCK
  chunk_blueprint.emplace(::pal::shell::io::output_chunk_blueprint(executor));
  inline_blueprint.emplace(::pal::shell::io::inline_read_blueprint(executor));
#endif
  // No fallible startup work after publication. Runtime invariant failures
  // are not an alternate initialization result.
  run_ready();
  return std::monostate{};
}

void Engine::Impl::reactor_main() noexcept {
  auto outcome = start_reactor();
  if(!std::holds_alternative<std::monostate>(outcome)) {
    executor = nullptr;
    startup.outcome = std::move(outcome);
    startup.ready.count_down();
  }
}

EngineInitOutcome Engine::Impl::initialize() noexcept {
  if(auto failure = reactor.start([](void* state) { static_cast<Impl*>(state)->reactor_main(); }, this))
    return EngineInitFailure{EngineInitStage::thread, failure->code};
  startup.ready.wait();
  if(!std::holds_alternative<std::monostate>(startup.outcome)) {
    reactor.join();
    if(auto failure = std::get_if<LoopInitFailure>(&startup.outcome)) return EngineInitFailure{EngineInitStage::loop, failure->code};
    if(auto failure = std::get_if<ExecutorInitFailure>(&startup.outcome)) return EngineInitFailure{EngineInitStage::executor, failure->code};
    require_lifecycle_transition(false);
  }
  return std::nullopt;
}

void Engine::Impl::notify(const Event& event) {
  delivering = this;
#if defined(__cpp_exceptions)
  try {
    if(notifier) notifier(event);
  } catch(...) { ++notification_errors; }
#else
  if(notifier) notifier(event);
#endif
  delivering = nullptr;
}

#ifdef PAL_SHELL_GENERATED_CLOCK
bool Engine::Impl::reserve_response() noexcept {
  auto count = response_count.load(std::memory_order_relaxed);
  while(count < response_capacity)
    if(response_count.compare_exchange_weak(count, count + 1, std::memory_order_relaxed)) return true;
  return false;
}

void Engine::Impl::begin_response(RequestIdentity request) noexcept {
  for(auto& slot : response_pending)
    if(!slot) {
      slot = request;
      return;
    }
  require_lifecycle_transition(false);
}

bool Engine::Impl::take_response(const Event& event) noexcept {
  if(!event.request && (event.event_kind == "terminal" || event.event_kind == "wait_expired")) return false;
  for(auto& slot : response_pending)
    if(slot == RequestIdentity{event.request}) {
      slot.reset();
      return true;
    }
  require_lifecycle_transition(false);
  return false;
}

void Engine::Impl::release_response() noexcept { require_lifecycle_transition(response_count.fetch_sub(1, std::memory_order_relaxed) > 0); }

void Engine::Impl::inline_completed(::pal::shell::io::InlineReadResult result) noexcept {
  require_lifecycle_transition(notice_count && notices[notice_head]->snapshot.read.has_value());
  auto& notice = *notices[notice_head];
  auto& event = notice.snapshot.event;
  if(result.has_error()) event.observation_error = "inline OOM";
  else {
    auto receipt = ::pal::shell::io::consume_inline_read(std::move(result).value());
    if(receipt.failure) {
      const auto failure = *receipt.failure;
#if defined(__cpp_exceptions)
      try {
#endif
        event.observation_error = failure.error_stream ? "stderr inline observation: " : "stdout inline observation: ";
#ifdef _WIN32
        event.observation_error += uv_strerror(failure.code);
#else
      event.observation_error += std::error_code(-failure.code, std::generic_category()).message();
#endif
#if defined(__cpp_exceptions)
      } catch(...) { event.observation_error = "inline IO error"; }
#endif
    } else {
      event.stdout_bytes = std::move(receipt.out);
      event.stderr_bytes = std::move(receipt.err);
      event.inline_output = true;
    }
  }
  notice.snapshot.read.reset();
  using State = ::pal::shell::domain::NoticePump::State;
  if(notice_pump.state() == State::Submitting) require_lifecycle_transition(notice_pump.inline_done());
  else {
    require_lifecycle_transition(notice_pump.async_done());
    pump_notices();
    maybe_shutdown();
  }
}

void Engine::Impl::pump_notices() noexcept {
  using State = ::pal::shell::domain::NoticePump::State;
  require_lifecycle_transition(notice_pump.state() == State::Pumping);
  while(notice_count) {
    auto& notice = *notices[notice_head];
    if(notice.snapshot.read) {
#if defined(__cpp_exceptions)
      try {
#endif
        ::pal::shell::io::InlineReadJob job{&loop, std::move(*notice.snapshot.read)};
        require_lifecycle_transition(notice_pump.submit());
        auto runner = ff::make_fast_runner_view(*inline_blueprint, InlineReceiver{this});
        runner(std::move(job));
        if(notice_pump.state() == State::Submitting) {
          require_lifecycle_transition(notice_pump.suspended());
          return;
        }
        require_lifecycle_transition(notice_pump.state() == State::Pumping);
        continue;
#if defined(__cpp_exceptions)
      } catch(...) {
        notice.snapshot.read.reset();
        notice.snapshot.event.observation_error = "inline OOM";
      }
#endif
    }
    notify(notice.snapshot.event);
    if(notice.response) release_response();
    notices[notice_head].reset();
    notice_head = (notice_head + 1) % notices.size();
    --notice_count;
  }
  require_lifecycle_transition(notice_pump.empty());
}

bool Engine::Impl::reserve_request() noexcept {
  auto count = queued.load(std::memory_order_relaxed);
  while(count < ingress_capacity) {
    if(queued.compare_exchange_weak(count, count + 1, std::memory_order_relaxed)) return true;
  }
  return false;
}
#endif

void Engine::Impl::emit(Snapshot snapshot) {
#ifdef PAL_SHELL_GENERATED_CLOCK
  require_lifecycle_transition(notice_count < notices.size());
  const bool response = take_response(snapshot.event);
  const auto tail = (notice_head + notice_count++) % notices.size();
  notices[tail].emplace(Notice{std::move(snapshot), response});
  if(notice_pump.state() == ::pal::shell::domain::NoticePump::State::Idle) {
    require_lifecycle_transition(notice_pump.kick());
    pump_notices();
  }
#else
  notify(snapshot.event);
#endif
}

void Engine::Impl::emit(Event event) {
  Snapshot snapshot;
  snapshot.event = std::move(event);
  emit(std::move(snapshot));
}

void Engine::Impl::fail(id_t request, const std::string& error) {
  Event event;
  event.request = request;
  event.status = control_status_name(ControlStatus::rejected);
  event.error = error;
  emit(std::move(event));
}

void Engine::Impl::reject(RequestIdentity request, LocalStateRejection failure) {
  fail(request.value(), std::string(::pal::shell::domain::rejection_diagnostic(failure)));
}

Engine::Impl::SessionLookup Engine::Impl::lookup(SessionIdentity id, LookupIntent intent) noexcept {
  require_owner_lane();
  auto found = sessions.find(id);
  if(found == sessions.end()) return SessionLookup{LookupFailure::unknown_or_retired};
  std::optional<LookupFailure> failure;
  {
    auto read = found->second.read();
    failure = ::pal::shell::domain::lookup_failure({true, read->exposed, read->output_release.started(), intent});
  }
  if(failure) return SessionLookup{*failure};
  return SessionLookup{SessionScope{this, id, &found->second}};
}

Engine::Impl::SessionLookup Engine::Impl::lookup_or_reject(RequestIdentity request, SessionIdentity id, LookupIntent intent) {
  auto result = lookup(id, intent);
  if(!result) fail(request.value(), std::string(::pal::shell::domain::lookup_diagnostic(result.failure())));
  return result;
}

id_t Engine::Impl::now() {
  uv_update_time(&loop);
  return uv_now(&loop);
}

Engine::Impl::SessionScope Engine::Impl::live_session(SessionIdentity id) noexcept {
  require_owner_lane();
  auto found = sessions.find(id);
  require_lifecycle_transition(found != sessions.end());
  return SessionScope{this, id, &found->second};
}

void Engine::Impl::handle_closed(SessionIdentity id) noexcept {
  require_owner_lane();
  auto live = sessions.find(id);
  if(live != sessions.end()) {
    require_lifecycle_transition(live->second->lifetime.unpin());
    return;
  }
  auto retired = retired_sessions.find(id);
  require_lifecycle_transition(retired != retired_sessions.end());
  require_lifecycle_transition(retired->second->lifetime.unpin());
  if(retired->second->lifetime.joined()) retired_sessions.erase(retired);
}

::pal::shell::io::OutputReleaseResult Engine::Impl::release_files(SessionView session) noexcept {
  require_lifecycle_transition(session->result.finished());
  require_lifecycle_transition(session->output_release.attempt());
  auto receipt = session->files ? session->files->release() : ::pal::shell::io::OutputReleaseResult{};
  if(!receipt) require_lifecycle_transition(session->output_release.confirm(true));
  return receipt;
}

void Engine::Impl::retire_session(SessionIdentity id) noexcept {
  require_owner_lane();
  auto found = sessions.find(id);
  require_lifecycle_transition(found != sessions.end() && found->second->result.finished());
  require_lifecycle_transition(found->second->lifetime.retire());
  if(found->second->lifetime.joined()) sessions.erase(found);
  else require_lifecycle_transition(retired_sessions.insert(sessions.extract(found)).inserted);
}

void Engine::Impl::maybe_shutdown() {
  if(!stopping) return;
#ifdef PAL_SHELL_GENERATED_CLOCK
  if(active_chunk_reads || notice_count || response_count.load(std::memory_order_relaxed)) return;
  if(notice_pump.state() == ::pal::shell::domain::NoticePump::State::Closed) return;
#endif
  for(auto& item : sessions)
    if(!item.second.read()->result.finished()) return;
  while(!sessions.empty()) retire_session(sessions.begin()->first);
  completed.clear();
#ifdef PAL_SHELL_GENERATED_CLOCK
  require_lifecycle_transition(notice_pump.stop());
#endif
  executor->close();
}

Engine::Impl::ActiveIds Engine::Impl::live_ids() const noexcept {
  ActiveIds ids;
  require_lifecycle_transition(sessions.size() <= ids.values.size());
  for(const auto& item : sessions) ids.values[ids.count++] = item.first;
  return ids;
}

void Engine::Impl::schedule_shutdown() noexcept {
  executor->dispatch(ff::task_wrapper_sbo([this]() noexcept {
    stopping = true;
    for(auto id : live_ids()) {
      auto found = sessions.find(id);
      if(found != sessions.end()) {
        auto session = live_session(id);
        if(!session->result.finished()) session->controller.cancel(true);
      }
    }
    maybe_shutdown();
  }));
}

void Engine::Impl::shutdown() {
#ifdef PAL_SHELL_GENERATED_CLOCK
  if(!ingress.close()) return;
  require_lifecycle_transition(ingress.wait_and_drain());
  schedule_shutdown();
#else
  {
    std::lock_guard<std::mutex> lock(ingress);
    if(closed) return;
    closed = true;
    schedule_shutdown();
  }
#endif
  reactor.join();
  notifier = {};
#ifdef PAL_SHELL_GENERATED_CLOCK
  require_lifecycle_transition(ingress.joined());
#endif
}
} // namespace portal::pal_shell
