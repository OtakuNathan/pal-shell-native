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
#include "native/domain/launch_admission.hpp"
#include "native/domain/flow_failure.hpp"
#include "native/io/poll_arm.hpp"
#include "native/io/timer_create.hpp"
#include "native/io/owner_thread.hpp"
#include "native/domain/bounded_id_source.hpp"
#include "native/contract/identity.hpp"
#ifdef PAL_SHELL_GENERATED_CLOCK
#include "native/domain/engine_ingress.hpp"
#include "native/io/async_output_chunk.hpp"
#include "native/io/async_inline_read.hpp"
#include "native/domain/notice_pump.hpp"
#include <lease/lease.hpp>
#else
#include "native/io/output_chunk_oracle.hpp"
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
unsigned Engine::owner_version() const noexcept {
#ifdef PAL_SHELL_GENERATED_CLOCK
  return 1;
#else
  return 0;
#endif
}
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
  struct Snapshot {
    Event event;
#ifdef PAL_SHELL_GENERATED_CLOCK
    std::optional<::pal::shell::io::InlineSources> read;
#endif
  };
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
    Timer* next = nullptr;
  };
  struct WaitJob {
    Impl* owner;
    SessionIdentity id;
    pid_t pid;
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
    Timer* timers = nullptr;
    ::pal::shell::io::OwnerThread waiter;
    WaitJob wait_job{};
    ff::flow_controller controller;
    ProcessAwaitable* awaitable = nullptr;
    explicit Session(Impl* owner_, SessionIdentity allocated, RequestIdentity request, id_t output_limit) noexcept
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
  using FlowFailure = ::pal::shell::domain::FlowFailure;
  using Result = ff::result_t<std::optional<ExitStatus>, FlowFailure>;
  struct SessionJob {
    Impl* owner;
    SessionIdentity id;
  };
  struct ProcessAwaitable final : ff::awaitable_base<ProcessAwaitable, std::optional<ExitStatus>, FlowFailure> {
    using async_result_type = Result;
    SessionJob job;
    explicit ProcessAwaitable(ff::result_t<SessionJob, FlowFailure>&& value) noexcept : job(std::move(value).value()) {}
    bool available() const noexcept { return true; }
    int submit() noexcept {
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
    void emplace(Result&& result) noexcept {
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
  };

  using Blueprint = decltype(ff::make_blueprint<SessionJob, FlowFailure>() | ff::via(static_cast<UvExecutor*>(nullptr)) |
                             ff::await<ProcessAwaitable>(static_cast<UvExecutor*>(nullptr)) | ff::end());

  uv_loop_t loop{};
  UvExecutor* executor = nullptr;     // Constructed and closed on its owning loop thread.
  std::optional<Blueprint> blueprint; // Engine-owned; retained through reactor drain/join.
#ifdef PAL_SHELL_GENERATED_CLOCK
  using ChunkBlueprint = decltype(::pal::shell::io::output_chunk_blueprint(nullptr));
  std::optional<ChunkBlueprint> chunk_blueprint;
  using InlineBlueprint = decltype(::pal::shell::io::inline_read_blueprint(nullptr));
  std::optional<InlineBlueprint> inline_blueprint;
  unsigned active_chunk_reads = 0;
  struct ChunkReceiver {
    using value_type = ::pal::shell::io::OutputChunkResult;
    Impl* owner;
    RequestIdentity request;
    OutputIdentity output;
    bool error_stream;
    void emplace(value_type&& result) noexcept {
      require_lifecycle_transition(owner->active_chunk_reads > 0);
      --owner->active_chunk_reads;
      auto receipt =
          result.has_value() ? ::pal::shell::io::consume_output_chunk(std::move(result).value()) : ::pal::shell::io::OutputChunkReceipt{{}, UV_ENOMEM};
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
  };
  struct InlineReceiver {
    using value_type = ::pal::shell::io::InlineReadResult;
    Impl* owner; // Notification pump/FF physical drain precedes Impl destruction.
    void emplace(value_type&& result) noexcept { owner->inline_completed(std::move(result)); }
  };
#endif
  using BlueprintView = decltype(ff::runner_impl::borrow_blueprint(static_cast<Blueprint*>(nullptr)));
  static_assert(std::is_nothrow_move_constructible_v<Blueprint>);
  // The public constructor is synchronous. This one-shot receipt belongs to
  // the Engine (not a caller stack) and is published before work is admitted.
  struct LoopInitFailure {
    int code;
  };
  struct ExecutorInitFailure {
    int code;
  };
  using StartupOutcome = std::variant<std::monostate, LoopInitFailure, ExecutorInitFailure>;
  struct StartupReceipt {
    std::latch ready{1};
    StartupOutcome outcome;
  } startup;
  ::pal::shell::io::OwnerThread reactor;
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
#ifdef PAL_SHELL_GENERATED_CLOCK
  static constexpr unsigned response_capacity = ingress_capacity + 1;
  std::atomic<unsigned> response_count{0};
  std::array<std::optional<RequestIdentity>, response_capacity> response_pending{};
  // At most one unsolicited wake/terminal per accepted control/launch plus
  // the 32 existing sessions and shutdown. The fixed ring reserves ample
  // room beyond the 257 outstanding response credits; no producer waits.
  struct Notice {
    Snapshot snapshot;
    bool response;
  };
  std::array<std::optional<Notice>, 1024> notices{};
  std::size_t notice_head = 0, notice_count = 0;
  ::pal::shell::domain::NoticePump notice_pump;
#endif
  std::atomic<int> notification_errors{0};
  std::function<void(const Event&)> notifier;
  std::map<SessionIdentity, SessionEntry> sessions;
  // Unexposed logically retired entries retain their data until all
  // registered libuv handles have delivered their physical close receipts.
  std::map<SessionIdentity, SessionEntry> retired_sessions;
  struct CompletedSessions {
    std::array<SessionIdentity, 32> values{};
    std::size_t count = 0;
    auto begin() noexcept { return values.begin(); }
    auto end() noexcept { return values.begin() + count; }
    void push_back(SessionIdentity id) noexcept {
      require_lifecycle_transition(count < values.size());
      values[count++] = id;
    }
    void erase(decltype(values.begin()) first, decltype(values.begin()) last) noexcept {
      const auto removed = last - first;
      std::move(last, end(), first);
      count -= removed;
    }
    void erase(decltype(values.begin()) item) noexcept { erase(item, item + 1); }
    void clear() noexcept { count = 0; }
  } completed;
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

  StartupOutcome start_reactor() noexcept {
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

  void reactor_main() noexcept {
    auto outcome = start_reactor();
    if(!std::holds_alternative<std::monostate>(outcome)) {
      executor = nullptr;
      startup.outcome = std::move(outcome);
      startup.ready.count_down();
    }
  }

  explicit Impl(unsigned capacity, id_t first, id_t end, std::string directory) noexcept
      : completed_capacity(capacity), generation_ids(first, end), local_id_range(end != 0), output_dir(std::move(directory)) {}
  EngineInitOutcome initialize() noexcept {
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
  ~Impl() {
    if(reactor.joinable()) shutdown();
  }

  void notify(const Event& event) {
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
  bool reserve_response() noexcept {
    auto count = response_count.load(std::memory_order_relaxed);
    while(count < response_capacity)
      if(response_count.compare_exchange_weak(count, count + 1, std::memory_order_relaxed)) return true;
    return false;
  }
  void begin_response(RequestIdentity request) noexcept {
    for(auto& slot : response_pending)
      if(!slot) {
        slot = request;
        return;
      }
    require_lifecycle_transition(false);
  }
  bool take_response(const Event& event) noexcept {
    if(!event.request && (event.event_kind == "terminal" || event.event_kind == "wait_expired")) return false;
    for(auto& slot : response_pending)
      if(slot == RequestIdentity{event.request}) {
        slot.reset();
        return true;
      }
    require_lifecycle_transition(false);
    return false;
  }
  void release_response() noexcept { require_lifecycle_transition(response_count.fetch_sub(1, std::memory_order_relaxed) > 0); }
  void inline_completed(::pal::shell::io::InlineReadResult result) noexcept {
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
  void pump_notices() noexcept {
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
#endif
  void emit(Snapshot snapshot) {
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
  void emit(Event event) {
    Snapshot snapshot;
    snapshot.event = std::move(event);
    emit(std::move(snapshot));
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
#ifdef PAL_SHELL_GENERATED_CLOCK
      begin_response(RequestIdentity{request});
#endif
#if defined(__cpp_exceptions)
      try {
        work();
      } catch(const std::exception& e) { fail(request, e.what()); }
#else
      work();
#endif
    });
#ifdef PAL_SHELL_GENERATED_CLOCK
    if(!reserve_response()) return PostAdmission::capacity;
    if(!reserve_request()) {
      release_response();
      return PostAdmission::capacity;
    }
    // The public request boundary is always asynchronous. An owner callback
    // may submit another event without recursive notifier delivery.
    const bool dispatched = executor->try_dispatch_batch(&task, 1) == 1;
#else
    queued.fetch_add(1, std::memory_order_relaxed);
    const bool dispatched = executor->try_dispatch(std::move(task));
#endif
    if(!dispatched) {
      queued.fetch_sub(1, std::memory_order_relaxed);
#ifdef PAL_SHELL_GENERATED_CLOCK
      release_response();
#endif
      return PostAdmission::executor_closed;
    }
    return PostAdmission::accepted;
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
    for(auto* t = s->timers; t;) {
      auto* next = t->next;
      if(t->kind == kind) close_timer(t);
      t = next;
    }
  }
  ::pal::shell::io::TimerCreateOutcome reset_deadline(SessionView s) {
    cancel_timer(s, TimerKind::deadline);
    const auto clock = now();
    const auto deadline = s->lifecycle.view().deadline;
    if(deadline) return timer(s, TimerKind::deadline, deadline > clock ? deadline - clock : 0);
    return std::nullopt;
  }
  static void advance_observation(SessionView session) noexcept {
    auto next = ::pal::shell::domain::next_event_sequence(session->event_sequence);
    require_lifecycle_transition(next.has_value());
    session->event_sequence = *next;
  }
  Snapshot snapshot(SessionView s, RequestIdentity request, bool initial = false) {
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
  ::pal::shell::io::TimerCreateOutcome timer(SessionView s, TimerKind kind, id_t ms, RequestIdentity request = {}, bool initial = false) {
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
  ::pal::shell::io::PollArmOutcome arm(Poll* p) {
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
      if(auto failure = arm(value)) throw std::runtime_error(failure->diagnostic());
    } catch(...) {
      close_poll(value);
      throw;
    }
    return value;
  }
#else
  ::pal::shell::io::PollArmOutcome arm(Poll* p) {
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
  using PollOutcome = std::variant<Poll*, ::pal::shell::io::PollCreateFailure>;
  PollOutcome poll(SessionView s, int fd, bool error) {
    using ::pal::shell::io::PollCreateStage;
    using ::pal::shell::io::PollCreateFailure;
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
  void poll_arm_failed(SessionView s, Poll* poll, ::pal::shell::io::PollArmFailure failure) {
    s->error = failure.diagnostic();
    s->input.clear();
    if(poll->error) close_poll(std::exchange(s->errors, nullptr));
    else close_poll(std::exchange(s->output, nullptr));
    s->controller.cancel(true);
    settle(s);
  }
  using SpawnError =
      std::variant<::pal::shell::io::ThreadStartFailure, EngineClockOutcome, ::pal::shell::io::OutputCreateFailure, ::pal::shell::io::TimerCreateFailure
#ifndef _WIN32
                   ,
                   ::pal::shell::io::WaitStatusFailure, SpawnFailure, InputCreateFailure, ::pal::shell::io::PollCreateFailure
#endif
                   >;
  std::optional<SpawnError> spawn(SessionView s) {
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
  void request_stop(SessionView s) noexcept {
    if(s->result.settled()) return;
    require_lifecycle_transition(s->lifecycle.stop().applied());
    cancel_timer(s, TimerKind::watch);
    s->stop_cause = ::pal::shell::domain::first_stop_cause(s->stop_cause, StopCause::cancelled);
    signal_child(s->pid, s->tty && s->output ? s->output->fd : -1, SIGTERM);
    if(timer(s, TimerKind::kill, 1000)) signal_child(s->pid, s->tty && s->output ? s->output->fd : -1, SIGKILL);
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
    // Registry ownership lasts through FlowComplete; FF resets its cancel
    // handler before calling Receiver. Continuations only borrow this owner.
    ff::flow_runner<Blueprint, Receiver, ff::flow_controller*, BlueprintView> runner(ff::runner_impl::borrow_blueprint(&*blueprint), &s->controller,
                                                                                     Receiver{job});
    require_lifecycle_transition(sessions.try_emplace(job.id, std::move(s)).second);
    require_lifecycle_transition(runner(job));
  }
  void maybe_shutdown() {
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
          if(!session->result.finished()) session->controller.cancel(true);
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
        winsize size{}; size.ws_row = rows; size.ws_col = columns;
        if (ioctl(session->output->fd, TIOCSWINSZ, &size)) return impl_->reject(RequestIdentity{request}, LocalStateRejection::resize_failed);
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
}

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
