#include "runtime.h"
#include "input_file.h"
#include "native/domain/engine_clock.hpp"
#include "native/domain/engine_result_gate.hpp"
#include "native/domain/engine_handle_join.hpp"
#include "native/domain/engine_owned_output_release.hpp"
#include "native/domain/output_capture.hpp"
#include "native/domain/process_observation.hpp"
#include "native/domain/session_lookup.hpp"
#include "native/domain/local_state_rejection.hpp"
#include "native/domain/engine_admission_outcome.hpp"
#include "native/domain/bounded_id_source.hpp"
#include "native/contract/identity.hpp"
#ifdef PAL_SHELL_GENERATED_CLOCK
#include "native/domain/engine_ingress.hpp"
#include <lease/lease.hpp>
#endif
#include <cstdio>
#ifdef _WIN32
#include "output_windows.h"
#else
#include "output_files.h"
#include "native/io/posix_wait_status.hpp"
#endif
#include "process_posix.h"
#include <executor/uv_executor.h>
#include <flow/flow.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <deque>
#include <exception>
#include <fcntl.h>
#include <latch>
#ifdef _WIN32
#include <filesystem>
#endif
#include <map>
#ifndef PAL_SHELL_GENERATED_CLOCK
#include <mutex>
#endif
#include <set>
#include <signal.h>
#include <stdexcept>
#include <system_error>
#include <variant>
#ifndef _WIN32
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#else
#include <io.h>
#ifndef SIGKILL
#define SIGKILL 9
#endif
#endif

namespace portal::pal_shell {
namespace ff = flux_foundry;
using UvExecutor = flux_foundry::uv_executor;
static ::pal::shell::domain::BoundedIdSource next_ids{1, std::numeric_limits<id_t>::max()};

using SessionIdentity = ::pal::shell::contract::SessionId;
using RequestIdentity = ::pal::shell::contract::RequestId;
using OutputIdentity = ::pal::shell::contract::LocalOutputId;
using StopCause = ::pal::shell::domain::StopCause;
using ControlStatus = ::pal::shell::contract::ControlStatus;
using LocalStateRejection = ::pal::shell::domain::LocalStateRejection;
using PostAdmission = ::pal::shell::domain::PostAdmission;
using WriteLeaseIdentity = ::pal::shell::contract::WriteLeaseId;
using ::pal::shell::contract::control_status_name;

struct Engine::Impl {
  static thread_local Impl* delivering;
  struct Session;
  struct ProcessAwaitable;
  struct Poll {
#ifdef _WIN32
    uv_timer_t handle{};
#else
    uv_poll_t handle{};
#endif
    Impl* owner;
    SessionIdentity session_id;
    int fd;
    bool error;
  };
  enum class TimerKind { wait, deadline, kill, watch };
  struct Timer {
    uv_timer_t handle{};
    Impl* owner;
    SessionIdentity session_id;
    TimerKind kind;
    RequestIdentity request;
    bool initial;
    id_t generation = 0;
  };
  using ExitStatus = ::pal::shell::domain::ExitStatus;
  struct Session {
    Impl* owner;
    SessionIdentity id;
    std::string shell, command, cwd, error;
    StopCause stop_cause = StopCause::none;
    bool tty = false, exposed = false, delivered = false;
    EngineResultGate result;
    EngineHandleJoin lifetime;
    EngineOwnedOutputRelease output_release;
    bool result_delivered = false;
    bool allow_privilege = false;
    EngineClock lifecycle;
    ::pal::shell::contract::EventSequence event_sequence;
    ::pal::shell::contract::MonotonicTime finished_at;
    int wait_ms = 0, timeout_ms = 0, inline_limit = 0;
    std::optional<ExitStatus> exit_status;
    ::pal::shell::domain::OutputCaptureBudget capture;
    bool truncated = false;
    pid_t pid = -1;
    RequestIdentity initial_request;
    std::unique_ptr<OutputFiles> files;
    std::string input;
    std::optional<std::string> stdin_text;
    Poll* output = nullptr;
    Poll* errors = nullptr;
    std::vector<Timer*> timers;
    std::thread waiter;
    ff::lite_ptr<ff::flow_controller> controller = ff::make_lite_ptr<ff::flow_controller>();
    ProcessAwaitable* awaitable = nullptr;
    explicit Session(Impl* owner_, SessionIdentity allocated, RequestIdentity request, id_t output_limit)
        : owner(owner_), id(allocated), capture(output_limit), initial_request(request) {}
  };
  class SessionEntry final {
    std::unique_ptr<Session> owner;
#ifdef PAL_SHELL_GENERATED_CLOCK
    lease::access::exclusive_access<Session> authority;

  public:
    explicit SessionEntry(std::unique_ptr<Session> value) : owner(std::move(value)), authority(lease::access::make_rw(*owner)) {}
    auto operator->() noexcept { return authority.operator->(); }
    auto read() noexcept { return authority.borrow_ro(); }
#else
  public:
    explicit SessionEntry(std::unique_ptr<Session> value) : owner(std::move(value)) {}
    Session* operator->() noexcept { return owner.get(); }
    const Session* read() const noexcept { return owner.get(); }
#endif
    SessionEntry(const SessionEntry&) = delete;
    SessionEntry& operator=(const SessionEntry&) = delete;
  };
  // A view is private to the reactor call stack, never stored in FF jobs or
  // UV handles. The enclosing Scope maintains the physical lifetime while
  // the one retained Lease lineage mediates all object access.
  struct SessionScope;
  class SessionView final {
    SessionEntry* entry_;
    explicit SessionView(SessionEntry* entry) noexcept : entry_(entry) {}
    friend struct SessionScope;

  public:
    auto operator->() const noexcept { return entry_->operator->(); }
    auto read() const noexcept { return entry_->read(); }
  };
  struct SessionScope final {
  private:
    Impl* owner;
    SessionIdentity id;
    SessionView access;

  public:
    SessionScope(Impl* owner_, SessionIdentity id_, SessionEntry* entry) noexcept : owner(owner_), id(id_), access(entry) {
      require_lifecycle_transition(access->lifetime.pin());
    }
    SessionScope(const SessionScope&) = delete;
    SessionScope& operator=(const SessionScope&) = delete;
    SessionScope(SessionScope&& other) noexcept : owner(std::exchange(other.owner, nullptr)), id(other.id), access(other.access) {}
    SessionScope& operator=(SessionScope&&) = delete;
    ~SessionScope() {
      if(owner) owner->handle_closed(id);
    }
    [[nodiscard]] SessionView view() const noexcept {
      require_lifecycle_transition(owner != nullptr);
      return access;
    }
    auto operator->() const noexcept { return view().operator->(); }
  };
  static void require_lifecycle_transition(bool accepted) noexcept {
    if(!accepted) {
      std::fputs("shell engine: invalid lifecycle transition\n", stderr);
      std::terminate();
    }
  }
  using Result = ff::result_t<std::optional<ExitStatus>, std::exception_ptr>;
  struct SessionJob {
    Impl* owner;
    SessionIdentity id;
  };
  struct ProcessAwaitable final : ff::awaitable_base<ProcessAwaitable, std::optional<ExitStatus>, std::exception_ptr> {
    using async_result_type = Result;
    SessionJob job;
    explicit ProcessAwaitable(ff::result_t<SessionJob, std::exception_ptr>&& value) : job(std::move(value).value()) {}
    int submit() noexcept {
      retain();
      auto session = job.owner->live_session(job.id);
      session->awaitable = this;
      std::optional<std::string> failure;
      try {
        if(auto output_failure = session->owner->spawn(session.view())) failure = output_failure->diagnostic();
      } catch(const std::exception& e) {
        // Remaining allocator/process/library exception boundary.
        failure = e.what();
      }
      if(failure) {
        session->error = std::move(*failure);
        session->awaitable = nullptr;
        require_lifecycle_transition(session->result.settled_spawn_failure());
        release();
        return -1;
      }
      return 0;
    }
    void cancel() noexcept {
      // Cancellation may arrive after the result has been retired. Its
      // exact old identity must not reacquire a new session.
      auto found = job.owner->sessions.find(job.id);
      if(found != job.owner->sessions.end()) {
        auto session = job.owner->live_session(job.id);
        job.owner->request_stop(session.view());
      }
    }
  };
  struct Receiver {
    using value_type = Result;
    SessionJob job;
    void emplace(Result&&) noexcept {
      auto session = job.owner->live_session(job.id);
      require_lifecycle_transition(session->result.flow_completed());
      job.owner->complete(session.view());
    }
  };

  using Blueprint = decltype(ff::make_blueprint<SessionJob>() | ff::via(static_cast<UvExecutor*>(nullptr)) |
                             ff::await<ProcessAwaitable>(static_cast<UvExecutor*>(nullptr)) | ff::end());

  uv_loop_t loop{};
  UvExecutor* executor = nullptr;    // Constructed and closed on its owning loop thread.
  ff::lite_ptr<Blueprint> blueprint; // Immutable graph; executor belongs to this runtime.
  // The public constructor is synchronous. This one-shot receipt belongs to
  // the Engine (not a caller stack) and is published before work is admitted.
  struct LoopInitFailure {
    int code;
  };
  struct ExecutorInitFailure {
    int code;
  };
  using StartupOutcome = std::variant<std::monostate, LoopInitFailure, ExecutorInitFailure, std::exception_ptr>;
  struct StartupReceipt {
    std::latch ready{1};
    StartupOutcome outcome;
  } startup;
  std::thread reactor;
#ifndef NDEBUG
  std::thread::id reactor_identity;
#endif
#ifdef PAL_SHELL_GENERATED_CLOCK
  using Ingress = ::pal::shell::domain::EngineIngress;
  Ingress ingress;
#else
  std::mutex ingress;
  bool closed = false;
#endif
  bool stopping = false;
  // External requests cannot consume the slots needed by process completions,
  // FF continuations (at most 32 live sessions), and shutdown.
  static constexpr unsigned ingress_capacity = 256;
  static constexpr unsigned executor_capacity = 1024;
  std::atomic<unsigned> queued{0};
  std::atomic<int> notification_errors{0};
  std::function<void(const Event&)> notifier;
  std::map<SessionIdentity, SessionEntry> sessions;
  // Unexposed logically retired entries retain their data until all
  // registered libuv handles have delivered their physical close receipts.
  std::map<SessionIdentity, SessionEntry> retired_sessions;
  std::deque<SessionIdentity> completed;
  std::set<WriteLeaseIdentity> write_leases;
  unsigned completed_capacity;

  ::pal::shell::domain::BoundedIdSource generation_ids;
  const bool local_id_range;
  const std::string output_dir;

  [[nodiscard]] std::optional<id_t> allocate_id() noexcept { return local_id_range ? generation_ids.acquire() : next_ids.acquire(); }

  // Construct only after uv_loop_init succeeds. The executor's destructor
  // requests asynchronous handle close; drain it even on startup failure
  // before returning the error to the public constructor.
  struct ReactorLoop final {
    uv_loop_t* loop;
    explicit ReactorLoop(uv_loop_t* initialized) noexcept : loop(initialized) {}
    ReactorLoop(const ReactorLoop&) = delete;
    ReactorLoop& operator=(const ReactorLoop&) = delete;
    ~ReactorLoop() noexcept {
      if(uv_loop_alive(loop)) uv_run(loop, UV_RUN_DEFAULT);
      require_lifecycle_transition(uv_loop_close(loop) == 0);
    }
  };

  void run_ready() noexcept {
    startup.ready.count_down();
    uv_run(&loop, UV_RUN_DEFAULT);
    executor = nullptr;
    require_lifecycle_transition(retired_sessions.empty());
  }

  StartupOutcome start_reactor() {
#ifndef NDEBUG
    reactor_identity = std::this_thread::get_id();
#endif
    if(int rc = uv_loop_init(&loop)) return LoopInitFailure{rc};
    ReactorLoop loop_owner{&loop};
    UvExecutor local(std::nothrow, &loop, executor_capacity);
    if(local.error()) return ExecutorInitFailure{local.error()};
    executor = &local;
    auto bp = ff::make_blueprint<SessionJob>() | ff::via(executor) | ff::await<ProcessAwaitable>(executor) | ff::end();
    blueprint = ff::make_lite_ptr<Blueprint>(std::move(bp));
    // No fallible startup work after publication. Runtime invariant failures
    // are not an alternate initialization result.
    run_ready();
    return std::monostate{};
  }

  void reactor_main() noexcept {
    StartupOutcome outcome;
    try {
      outcome = start_reactor();
    } catch(...) {
      // FF allocation/library exception boundary only; UV status failures
      // have their own typed results. All owned resources have unwound.
      outcome = std::current_exception();
    }
    if(!std::holds_alternative<std::monostate>(outcome)) {
      executor = nullptr;
      startup.outcome = std::move(outcome);
      startup.ready.count_down();
    }
  }

  explicit Impl(unsigned capacity, id_t first, id_t end, std::string directory)
      : completed_capacity(capacity), generation_ids(first, end), local_id_range(end != 0), output_dir(std::move(directory)) {
    if(capacity < 1 || capacity > 32) throw std::invalid_argument("completed capacity must be 1..32");
    reactor = std::thread([this] { reactor_main(); });
    startup.ready.wait();
    if(!std::holds_alternative<std::monostate>(startup.outcome)) {
      reactor.join();
      // Existing public C++/CPython ABI is still exception-based.
      if(std::holds_alternative<LoopInitFailure>(startup.outcome)) throw std::runtime_error("uv_loop_init failed");
      if(auto failure = std::get_if<ExecutorInitFailure>(&startup.outcome)) throw std::runtime_error(uv_strerror(failure->code));
      std::rethrow_exception(std::get<std::exception_ptr>(startup.outcome));
    }
  }
  ~Impl() { shutdown(); }

  void emit(Event event) {
    delivering = this;
    try {
      if(notifier) notifier(event);
    } catch(...) { ++notification_errors; }
    delivering = nullptr;
  }
  void fail(id_t request, const std::string& error) {
    Event event;
    event.request = request;
    event.status = control_status_name(ControlStatus::rejected);
    event.error = error;
    emit(std::move(event));
  }
#ifdef PAL_SHELL_GENERATED_CLOCK
  struct PublishScope final {
    Ingress* gate;
    explicit PublishScope(Ingress* admitted) noexcept : gate(admitted) {}
    PublishScope(const PublishScope&) = delete;
    PublishScope& operator=(const PublishScope&) = delete;
    ~PublishScope() noexcept { require_lifecycle_transition(gate->published()); }
  };
  bool reserve_request() noexcept {
    auto count = queued.load(std::memory_order_relaxed);
    while(count < ingress_capacity) {
      if(queued.compare_exchange_weak(count, count + 1, std::memory_order_relaxed)) return true;
    }
    return false;
  }
#endif
  void reject(RequestIdentity request, LocalStateRejection failure) { fail(request.value(), std::string(::pal::shell::domain::rejection_diagnostic(failure))); }
  template <class F> [[nodiscard]] PostAdmission post(id_t request, F work) {
#ifdef PAL_SHELL_GENERATED_CLOCK
    switch(ingress.acquire_post()) {
    case Ingress::PostResult::accepted:
      break;
    case Ingress::PostResult::closed:
      return PostAdmission::closed;
    case Ingress::PostResult::unbound:
      return PostAdmission::unbound;
    case Ingress::PostResult::capacity:
      return PostAdmission::capacity;
    }
    PublishScope publication{&ingress};
#else
    std::lock_guard<std::mutex> lock(ingress);
    if(closed) return PostAdmission::closed;
    if(!notifier) return PostAdmission::unbound;
    if(queued.load(std::memory_order_relaxed) >= ingress_capacity) return PostAdmission::capacity;
#endif
    ff::task_wrapper_sbo task([this, request, work = std::move(work)]() mutable noexcept {
      queued.fetch_sub(1, std::memory_order_relaxed);
      try {
        work();
      } catch(const std::exception& e) { fail(request, e.what()); }
    });
#ifdef PAL_SHELL_GENERATED_CLOCK
    if(!reserve_request()) return PostAdmission::capacity;
    // The public request boundary is always asynchronous. An owner callback
    // may submit another event without recursive notifier delivery.
    const bool dispatched = executor->try_dispatch_batch(&task, 1) == 1;
#else
    queued.fetch_add(1, std::memory_order_relaxed);
    const bool dispatched = executor->try_dispatch(std::move(task));
#endif
    if(!dispatched) {
      queued.fetch_sub(1, std::memory_order_relaxed);
      return PostAdmission::executor_closed;
    }
    return PostAdmission::accepted;
  }
  // The existing synchronous API exposes pre-submission rejection as an
  // exception. The native publication contract itself is typed.
  template <class F> void post_compat(id_t request, F work) {
    auto result = post(request, std::move(work));
    if(result != PostAdmission::accepted) throw std::runtime_error(std::string(::pal::shell::domain::post_diagnostic(result)));
  }
  void require_owner_lane() const noexcept {
#ifndef NDEBUG
    require_lifecycle_transition(std::this_thread::get_id() == reactor_identity);
#endif
  }
  using LookupIntent = ::pal::shell::domain::SessionLookupIntent;
  using LookupFailure = ::pal::shell::domain::SessionLookupFailure;
  class SessionLookup final {
    std::variant<SessionScope, LookupFailure> result_;

  public:
    explicit SessionLookup(SessionScope scope) noexcept : result_(std::move(scope)) {}
    explicit SessionLookup(LookupFailure failure) noexcept : result_(failure) {}
    [[nodiscard]] explicit operator bool() const noexcept { return std::holds_alternative<SessionScope>(result_); }
    [[nodiscard]] LookupFailure failure() const noexcept {
      auto* failure = std::get_if<LookupFailure>(&result_);
      require_lifecycle_transition(failure != nullptr);
      return *failure;
    }
    [[nodiscard]] SessionView view() noexcept {
      auto* scope = std::get_if<SessionScope>(&result_);
      require_lifecycle_transition(scope != nullptr);
      return scope->view();
    }
    auto operator->() noexcept { return view().operator->(); }
  };
  [[nodiscard]] SessionLookup lookup(SessionIdentity id, LookupIntent intent) noexcept {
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
  [[nodiscard]] SessionLookup lookup_or_reject(RequestIdentity request, SessionIdentity id, LookupIntent intent = LookupIntent::observation) {
    auto result = lookup(id, intent);
    if(!result) fail(request.value(), std::string(::pal::shell::domain::lookup_diagnostic(result.failure())));
    return result;
  }
  id_t now() {
    uv_update_time(&loop);
    return uv_now(&loop);
  }
  SessionScope live_session(SessionIdentity id) noexcept {
    require_owner_lane();
    auto found = sessions.find(id);
    require_lifecycle_transition(found != sessions.end());
    return SessionScope{this, id, &found->second};
  }
  void handle_closed(SessionIdentity id) noexcept {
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
  ::pal::shell::io::OutputReleaseResult release_files(SessionView session) noexcept {
    require_lifecycle_transition(session->result.finished());
    require_lifecycle_transition(session->output_release.attempt());
    auto receipt = session->files ? session->files->release() : ::pal::shell::io::OutputReleaseResult{};
    if(!receipt) require_lifecycle_transition(session->output_release.confirm(true));
    return receipt;
  }
  void retire_session(SessionIdentity id) noexcept {
    require_owner_lane();
    auto found = sessions.find(id);
    require_lifecycle_transition(found != sessions.end() && found->second->result.finished());
    require_lifecycle_transition(found->second->lifetime.retire());
    if(found->second->lifetime.joined()) sessions.erase(found);
    else require_lifecycle_transition(retired_sessions.insert(sessions.extract(found)).inserted);
  }
  void cancel_timer(SessionView s, TimerKind kind) {
    for(auto* t : std::vector<Timer*>(s->timers))
      if(t->kind == kind) close_timer(t);
  }
  void reset_deadline(SessionView s) {
    cancel_timer(s, TimerKind::deadline);
    const auto clock = now();
    const auto deadline = s->lifecycle.view().deadline;
    if(deadline) timer(s, TimerKind::deadline, deadline > clock ? deadline - clock : 0);
  }
  static void advance_observation(SessionView session) noexcept {
    auto next = ::pal::shell::domain::next_event_sequence(session->event_sequence);
    require_lifecycle_transition(next.has_value());
    session->event_sequence = *next;
  }
  Event snapshot(SessionView s, RequestIdentity request, bool initial = false) {
    auto ro = s.read();
    Event event;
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
      }
    }
    if(ro->result.finished() && ro->exit_status) {
      event.has_returncode = true;
      event.returncode = ro->exit_status->returncode;
      event.signal = ro->exit_status->signal;
    }
    return event;
  }
  static void close_poll(Poll* poll) {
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
  static void close_timer(Timer* timer) {
    auto session = timer->owner->live_session(timer->session_id);
    std::erase(session->timers, timer);
    uv_timer_stop(&timer->handle);
    uv_close(reinterpret_cast<uv_handle_t*>(&timer->handle), [](uv_handle_t* handle) {
      auto* t = static_cast<Timer*>(handle->data);
      auto* owner = t->owner;
      const auto id = t->session_id;
      delete t;
      owner->handle_closed(id);
    });
  }
  void timer(SessionView s, TimerKind kind, id_t ms, RequestIdentity request = {}, bool initial = false) {
    auto* value = new Timer{{}, this, s->id, kind, request, initial, s->lifecycle.view().generation};
    int code = uv_timer_init(&loop, &value->handle);
    if(code) {
      delete value;
      throw std::runtime_error(uv_strerror(code));
    }
    value->handle.data = value;
    require_lifecycle_transition(s->lifetime.pin());
    try {
      s->timers.push_back(value);
    } catch(...) {
      close_timer(value);
      throw;
    }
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
            event.event_kind = "wait_expired";
            owner->emit(std::move(event));
          }
          close_timer(t);
          if(kind == TimerKind::deadline && !session->result.settled()) {
            session->stop_cause = ::pal::shell::domain::first_stop_cause(session->stop_cause, StopCause::deadline);
            session->controller->cancel(true);
          } else if(kind == TimerKind::kill && !session->result.settled()) {
            signal_child(session->pid, session->tty && session->output ? session->output->fd : -1, SIGKILL);
          }
        },
        ms, 0);
    if(code) {
      close_timer(value);
      throw std::runtime_error(uv_strerror(code));
    }
  }
  void capture_output(SessionView s, std::span<const char> bytes, bool error_stream) {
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
      s->controller->cancel(true);
      return;
    }
    require_lifecycle_transition(receipt.written == allowance.writable);
    if(allowance.writable != allowance.requested) {
      s->truncated = true;
      s->error = s->capture.limited() ? "output_limit_exceeded: retained output is incomplete" : "output byte counter overflow";
      s->controller->cancel(true);
    }
  }
#ifdef _WIN32
  void arm(Poll* p) {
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
                s->controller->cancel(true);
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
    if(code) throw std::runtime_error(uv_strerror(code));
  }
  Poll* poll(SessionView s, int fd, bool error) {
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
      arm(value);
    } catch(...) {
      close_poll(value);
      throw;
    }
    return value;
  }
#else
  void arm(Poll* p) {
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
          session->controller->cancel(true);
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
      } else owner->arm(poll);
    });
    if(code) throw std::runtime_error(uv_strerror(code));
  }
  Poll* poll(SessionView s, int fd, bool error) {
    auto* value = new Poll{{}, this, s->id, fd, error};
    if(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) {
      delete value;
      ::close(fd);
      throw std::runtime_error("nonblocking setup failed");
    }
    int code = uv_poll_init(&loop, &value->handle, fd);
    if(code) {
      delete value;
      ::close(fd);
      throw std::runtime_error(uv_strerror(code));
    }
    value->handle.data = value;
    require_lifecycle_transition(s->lifetime.pin());
    try {
      arm(value);
    } catch(...) {
      close_poll(value);
      throw;
    }
    return value;
  }
#endif
  std::optional<::pal::shell::io::OutputCreateFailure> spawn(SessionView s) {
    auto output = OutputFiles::create(output_dir, s->inline_limit != 0);
    if(auto failure = std::get_if<::pal::shell::io::OutputCreateFailure>(&output)) return *failure;
    s->files = std::get<std::unique_ptr<OutputFiles>>(std::move(output));
    std::unique_ptr<InputFile> input;
    if(s->stdin_text) {
      input = std::make_unique<InputFile>(*s->stdin_text);
      s->stdin_text.reset();
    }
    Child child =
        spawn_child(s->shell, s->command, s->cwd, s->tty, s->files->out, s->files->err, s->capture.limited(), s->allow_privilege, input ? input->fd() : -1);
    s->pid = child.pid;
    try {
      if(child.output >= 0) s->output = poll(s, std::exchange(child.output, -1), false);
      if(child.error >= 0) s->errors = poll(s, std::exchange(child.error, -1), true);
      timer(s, TimerKind::wait, s->wait_ms, s->initial_request, true);
      // Process setup still has its existing rollback/exception boundary.
      auto clock_start = s->lifecycle.start(now(), s->timeout_ms);
      if(!clock_start.applied()) throw std::runtime_error(std::string(clock_start.diagnostic()));
      if(s->timeout_ms) timer(s, TimerKind::deadline, s->timeout_ms);
      s->waiter = std::thread([this, id = s->id, pid = s->pid] {
        const int error = observe_exit(pid);
        executor->dispatch(ff::task_wrapper_sbo([this, id, error]() noexcept {
          auto s = live_session(id);
          s->waiter.join();
          if(error) s->error = "waitid failed: " + std::to_string(error);
          require_lifecycle_transition(s->result.observed_exit());
          // Retain the unreaped leader while retiring any surviving group members.
          signal_child(s->pid, s->tty && s->output ? s->output->fd : -1, SIGKILL);
          settle(s.view());
        }));
      });
    } catch(...) {
      signal_child(s->pid, s->tty && s->output ? s->output->fd : -1, SIGKILL);
      reap_child(s->pid);
      if(child.output >= 0) ::close(child.output);
      if(child.error >= 0) ::close(child.error);
      close_poll(std::exchange(s->output, nullptr));
      close_poll(std::exchange(s->errors, nullptr));
      for(auto* t : std::vector<Timer*>(s->timers)) close_timer(t);
      throw;
    }
    return std::nullopt;
  }
  void request_stop(SessionView s) noexcept {
    if(s->result.settled()) return;
    require_lifecycle_transition(s->lifecycle.stop().applied());
    cancel_timer(s, TimerKind::watch);
    s->stop_cause = ::pal::shell::domain::first_stop_cause(s->stop_cause, StopCause::cancelled);
    signal_child(s->pid, s->tty && s->output ? s->output->fd : -1, SIGTERM);
    try {
      timer(s, TimerKind::kill, 1000);
    } catch(...) { signal_child(s->pid, s->tty && s->output ? s->output->fd : -1, SIGKILL); }
  }
  void settle(SessionView s) {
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
  void complete(SessionView s) noexcept {
    if(!s->result.ready()) return;
    require_lifecycle_transition(s->result.publish());
    s->finished_at = ::pal::shell::contract::MonotonicTime{now()};
    require_lifecycle_transition(s->lifecycle.stop().applied());
    advance_observation(s);
    if(!s->lifecycle.view().watching) s->result_delivered = true;
    bool initial_delivered = s->exposed;
    for(auto* t : std::vector<Timer*>(s->timers)) {
      if(t->kind == TimerKind::wait) {
        emit(snapshot(s, t->request, t->initial));
        if(t->initial) initial_delivered = true;
      }
      close_timer(t);
    }
    if(!initial_delivered) emit(snapshot(s, s->initial_request, true));
    if(s->exposed) {
      auto event = snapshot(s, RequestIdentity{});
      event.event_kind = "terminal";
      emit(std::move(event));
    }
    completed.push_back(s->id);
    maybe_shutdown();
  }
  void begin(std::unique_ptr<Session> s) {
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
    ff::flow_runner<Blueprint, Receiver> runner(blueprint, s->controller, Receiver{job});
    require_lifecycle_transition(sessions.try_emplace(job.id, std::move(s)).second);
    runner(job);
  }
  void maybe_shutdown() {
    if(!stopping) return;
    for(auto& item : sessions)
      if(!item.second.read()->result.finished()) return;
    while(!sessions.empty()) retire_session(sessions.begin()->first);
    completed.clear();
    executor->close();
  }
  struct ActiveIds {
    std::array<SessionIdentity, 32> values{};
    std::size_t count = 0;
    auto begin() const noexcept { return values.begin(); }
    auto end() const noexcept { return values.begin() + count; }
  };
  ActiveIds live_ids() const noexcept {
    ActiveIds ids;
    require_lifecycle_transition(sessions.size() <= ids.values.size());
    for(const auto& item : sessions) ids.values[ids.count++] = item.first;
    return ids;
  }
  void schedule_shutdown() noexcept {
    executor->dispatch(ff::task_wrapper_sbo([this]() noexcept {
      stopping = true;
      for(auto id : live_ids()) {
        auto found = sessions.find(id);
        if(found != sessions.end()) {
          auto session = live_session(id);
          if(!session->result.finished()) session->controller->cancel(true);
        }
      }
      maybe_shutdown();
    }));
  }
  void shutdown() {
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
};

thread_local Engine::Impl* Engine::Impl::delivering = nullptr;

Engine::Engine(unsigned capacity, id_t first, id_t end, std::string directory) : impl_(std::make_unique<Impl>(capacity, first, end, std::move(directory))) {}
Engine::~Engine() = default;
void Engine::bind(std::function<void(const Event&)> notifier) {
#ifdef PAL_SHELL_GENERATED_CLOCK
  if(!impl_->ingress.begin_bind()) throw std::runtime_error("callback already bound or runtime closed");
  const bool ready = static_cast<bool>(notifier);
  impl_->notifier = std::move(notifier);
  Impl::require_lifecycle_transition(impl_->ingress.finish_bind(ready));
#else
  std::lock_guard<std::mutex> lock(impl_->ingress);
  if(impl_->closed || impl_->notifier) throw std::runtime_error("callback already bound or runtime closed");
  impl_->notifier = std::move(notifier);
#endif
}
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
  if(tty && stdin_text) throw std::invalid_argument("stdin_pty_conflict: stdin requires tty=false");
  if(inline_limit < -1) throw std::invalid_argument("invalid output budget");
  if(wait_ms < 0 || timeout_ms < 0) throw std::invalid_argument("negative timeout");
  for(const auto* value : {&shell, &command, &cwd})
    if(value->find('\0') != std::string::npos) throw std::invalid_argument("NUL in command/path");
#ifdef _WIN32
  if(shell.empty() || !std::filesystem::u8path(shell).is_absolute() || command.empty()) throw std::invalid_argument("absolute shell path and command required");
#else
  if(shell.empty() || shell.front() != '/' || command.empty()) throw std::invalid_argument("absolute shell path and command required");
#endif
  auto allocated = impl_->allocate_id();
  if(!allocated) throw std::runtime_error("local engine ID range exhausted");
  auto session = std::make_unique<Impl::Session>(impl_.get(), SessionIdentity{*allocated}, RequestIdentity{request}, output_limit);
  session->shell = std::move(shell);
  session->command = std::move(command);
  session->cwd = std::move(cwd);
  session->inline_limit = inline_limit;
  session->allow_privilege = allow_privilege;
  session->stdin_text = std::move(stdin_text);
  session->tty = tty;
  session->wait_ms = wait_ms;
  session->timeout_ms = timeout_ms;
  impl_->post_compat(request, [owner = impl_.get(), session = std::move(session)]() mutable {
    // Owning transfer to the reactor; the registry owns the sole Session.
    owner->begin(std::move(session));
  });
}
void Engine::read(id_t request, id_t id, int wait_ms) {
  if(wait_ms < 0) throw std::invalid_argument("negative wait budget");
  impl_->post_compat(request, [=, this] {
    auto session = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!session) return;
    if(session->result.finished()) impl_->emit(impl_->snapshot(session.view(), RequestIdentity{request}));
    else impl_->timer(session.view(), Impl::TimerKind::wait, wait_ms, RequestIdentity{request});
  });
}
void Engine::watch(id_t request, id_t id, int wait_ms, int extend_by_ms) {
  if(wait_ms <= 0 || wait_ms > 300000 || extend_by_ms < 0) throw std::invalid_argument("invalid watch budget");
  impl_->post_compat(request, [=, this] {
    auto s = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!s) return;
    if(s->result.exit_seen()) return impl_->reject(RequestIdentity{request}, LocalStateRejection::process_exited);
    auto clock_result = s->lifecycle.watch(impl_->now(), wait_ms, extend_by_ms);
    if(!clock_result.applied()) {
      impl_->fail(request, std::string(clock_result.diagnostic()));
      return;
    }
    impl_->cancel_timer(s.view(), Impl::TimerKind::watch);
    if(extend_by_ms) impl_->reset_deadline(s.view());
    impl_->timer(s.view(), Impl::TimerKind::watch, wait_ms);
    impl_->emit(impl_->snapshot(s.view(), RequestIdentity{request}));
  });
}
void Engine::extend(id_t request, id_t id, int extend_by_ms) {
  if(extend_by_ms <= 0) throw std::invalid_argument("positive extension required");
  impl_->post_compat(request, [=, this] {
    auto s = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!s) return;
    if(s->result.exit_seen()) return impl_->reject(RequestIdentity{request}, LocalStateRejection::process_exited);
    auto clock_result = s->lifecycle.extend(impl_->now(), extend_by_ms);
    if(!clock_result.applied()) {
      impl_->fail(request, std::string(clock_result.diagnostic()));
      return;
    }
    impl_->reset_deadline(s.view());
    impl_->emit(impl_->snapshot(s.view(), RequestIdentity{request}));
  });
}
void Engine::unwatch(id_t request, id_t id) {
  impl_->post_compat(request, [=, this] {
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
void Engine::write(id_t request, id_t id, std::string input) {
  impl_->post_compat(request, [this, request, id, input = std::move(input)] {
    auto session = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!session) return;
    if(!session->tty || !session->output || session->result.exit_seen() || session->stop_cause != StopCause::none)
      return impl_->reject(RequestIdentity{request}, LocalStateRejection::stdin_closed);
    if(session->input.size() + input.size() > 65536) return impl_->reject(RequestIdentity{request}, LocalStateRejection::input_buffer_full);
    session->input += input;
    impl_->arm(session->output);
    auto event = impl_->snapshot(session.view(), RequestIdentity{request});
    event.status = control_status_name(ControlStatus::input_accepted);
    impl_->emit(std::move(event));
  });
}
void Engine::resize(id_t request, id_t id, int rows, int columns) {
  if(rows < 1 || columns < 1 || rows > 65535 || columns > 65535) throw std::invalid_argument("invalid terminal size");
  impl_->post_compat(request, [=, this] {
    auto session = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!session) return;
    if(!session->tty || !session->output || session->result.exit_seen()) return impl_->reject(RequestIdentity{request}, LocalStateRejection::no_live_pty);
#ifdef _WIN32
    return impl_->reject(RequestIdentity{request}, LocalStateRejection::pty_unsupported);
#else
        winsize size{}; size.ws_row = rows; size.ws_col = columns;
        if (ioctl(session->output->fd, TIOCSWINSZ, &size)) return impl_->reject(RequestIdentity{request}, LocalStateRejection::resize_failed);
#endif
    impl_->emit(impl_->snapshot(session.view(), RequestIdentity{request}));
  });
}
void Engine::terminate(id_t request, id_t id) {
  impl_->post_compat(request, [=, this] {
    auto session = impl_->lookup_or_reject(RequestIdentity{request}, SessionIdentity{id});
    if(!session) return;
    if(!session->result.finished()) session->controller->cancel(true);
    impl_->emit(impl_->snapshot(session.view(), RequestIdentity{request}));
  });
}
void Engine::release(id_t request, id_t id) {
  impl_->post_compat(request, [=, this] {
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
void Engine::release_output(id_t request, id_t id) {
  impl_->post_compat(request, [=, this] {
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
void Engine::acknowledge(id_t request, id_t id, bool terminal) {
  impl_->post_compat(request, [=, this] {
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
void Engine::cancel_request(id_t request, id_t target) {
  impl_->post_compat(request, [=, this] {
    for(auto id : impl_->live_ids()) {
      auto found = impl_->sessions.find(id);
      if(found == impl_->sessions.end()) continue;
      auto session = impl_->live_session(id);
      if(session->initial_request == RequestIdentity{target} && !session->delivered && !session->result.finished()) session->controller->cancel(true);
      for(auto* timer : std::vector<Impl::Timer*>(session->timers)) {
        if(timer->kind == Impl::TimerKind::wait && timer->request == RequestIdentity{target} && !timer->initial) {
          auto event = impl_->snapshot(session.view(), RequestIdentity{target});
          event.status = control_status_name(ControlStatus::wait_cancelled);
          impl_->emit(std::move(event));
          Impl::close_timer(timer);
        }
      }
    }
    Event event;
    event.request = request;
    event.status = control_status_name(ControlStatus::cancel_requested);
    impl_->emit(std::move(event));
  });
}
void Engine::acquire_write(id_t request) {
  impl_->post_compat(request, [=, this] {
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
void Engine::release_write(id_t request, id_t lease) {
  impl_->post_compat(request, [=, this] {
    if(!impl_->write_leases.erase(WriteLeaseIdentity{lease})) return impl_->reject(RequestIdentity{request}, LocalStateRejection::invalid_write_lease);
    Event event;
    event.request = request;
    event.status = control_status_name(ControlStatus::write_released);
    impl_->emit(std::move(event));
  });
}
void Engine::close() {
  if(Impl::delivering == impl_.get()) throw std::runtime_error("close must be scheduled on the host thread, outside the native callback");
  impl_->shutdown();
}
int Engine::callback_errors() const { return impl_->notification_errors.load(); }
}
