#pragma once
#include "runtime.h"
#include "input_file.h"
#include "native/contract/identity.hpp"
#include "native/domain/bounded_id_source.hpp"
#include "native/domain/engine_admission_outcome.hpp"
#include "native/domain/engine_clock.hpp"
#include "native/domain/engine_handle_join.hpp"
#include "native/domain/engine_owned_output_release.hpp"
#include "native/domain/engine_result_gate.hpp"
#include "native/domain/flow_failure.hpp"
#include "native/domain/launch_admission.hpp"
#include "native/domain/local_state_rejection.hpp"
#include "native/domain/output_capture.hpp"
#include "native/domain/process_observation.hpp"
#include "native/domain/session_lookup.hpp"
#include "native/io/owner_thread.hpp"
#include "native/io/poll_arm.hpp"
#include "native/io/timer_create.hpp"
#ifdef PAL_SHELL_GENERATED_CLOCK
#include "native/domain/engine_ingress.hpp"
#include "native/domain/notice_pump.hpp"
#include "native/io/async_inline_read.hpp"
#include "native/io/async_output_chunk.hpp"
#include <lease/lease.hpp>
#else
#include "native/io/output_chunk_oracle.hpp"
#endif
#include <cstdio>
#ifdef _WIN32
#include "output_windows.h"
#else
#include "native/io/posix_wait_status.hpp"
#include "output_files.h"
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
    int submit() noexcept;
    void cancel() noexcept;
  };
  struct Receiver {
    using value_type = Result;
    SessionJob job;
    void emplace(Result&& result) noexcept;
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
    void emplace(value_type&& result) noexcept;
  };
  struct InlineReceiver {
    using value_type = ::pal::shell::io::InlineReadResult;
    Impl* owner; // Notification pump/FF physical drain precedes Impl destruction.
    void emplace(value_type&& result) noexcept;
  };
#endif
  using BlueprintView = decltype(ff::runner_impl::borrow_blueprint(static_cast<Blueprint*>(nullptr)));
  static_assert(std::is_nothrow_move_constructible_v<Blueprint>);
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
  static constexpr unsigned ingress_capacity = 256;
  static constexpr unsigned executor_capacity = 1024;
  std::atomic<unsigned> queued{0};
#ifdef PAL_SHELL_GENERATED_CLOCK
  static constexpr unsigned response_capacity = ingress_capacity + 1;
  std::atomic<unsigned> response_count{0};
  std::array<std::optional<RequestIdentity>, response_capacity> response_pending{};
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

#ifdef PAL_SHELL_GENERATED_CLOCK
  struct PublishScope final {
    Ingress* gate;
    explicit PublishScope(Ingress* admitted) noexcept : gate(admitted) {}
    PublishScope(const PublishScope&) = delete;
    PublishScope& operator=(const PublishScope&) = delete;
    ~PublishScope() noexcept { require_lifecycle_transition(gate->published()); }
  };
#endif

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

  struct ActiveIds {
    std::array<SessionIdentity, 32> values{};
    std::size_t count = 0;
    auto begin() const noexcept { return values.begin(); }
    auto end() const noexcept { return values.begin() + count; }
  };

#ifndef _WIN32
  using PollOutcome = std::variant<Poll*, ::pal::shell::io::PollCreateFailure>;
#endif
  using SpawnError =
      std::variant<::pal::shell::io::ThreadStartFailure, EngineClockOutcome, ::pal::shell::io::OutputCreateFailure, ::pal::shell::io::TimerCreateFailure
#ifndef _WIN32
                   ,
                   ::pal::shell::io::WaitStatusFailure, SpawnFailure, InputCreateFailure, ::pal::shell::io::PollCreateFailure
#endif
                   >;

  // Reactor lifecycle & ingress (engine_reactor.cpp)
  explicit Impl(unsigned capacity, id_t first, id_t end, std::string directory) noexcept;
  ~Impl();
  [[nodiscard]] std::optional<id_t> allocate_id() noexcept;
  void run_ready() noexcept;
  StartupOutcome start_reactor() noexcept;
  void reactor_main() noexcept;
  EngineInitOutcome initialize() noexcept;
  void notify(const Event& event);
#ifdef PAL_SHELL_GENERATED_CLOCK
  bool reserve_response() noexcept;
  void begin_response(RequestIdentity request) noexcept;
  bool take_response(const Event& event) noexcept;
  void release_response() noexcept;
  void inline_completed(::pal::shell::io::InlineReadResult result) noexcept;
  void pump_notices() noexcept;
  bool reserve_request() noexcept;
#endif
  void emit(Snapshot snapshot);
  void emit(Event event);
  void fail(id_t request, const std::string& error);
  void reject(RequestIdentity request, LocalStateRejection failure);
  void require_owner_lane() const noexcept {
#ifndef NDEBUG
    require_lifecycle_transition(std::this_thread::get_id() == reactor_identity);
#endif
  }
  [[nodiscard]] SessionLookup lookup(SessionIdentity id, LookupIntent intent) noexcept;
  [[nodiscard]] SessionLookup lookup_or_reject(RequestIdentity request, SessionIdentity id, LookupIntent intent = LookupIntent::observation);
  id_t now();
  SessionScope live_session(SessionIdentity id) noexcept;
  void handle_closed(SessionIdentity id) noexcept;
  ::pal::shell::io::OutputReleaseResult release_files(SessionView session) noexcept;
  void retire_session(SessionIdentity id) noexcept;
  void maybe_shutdown();
  ActiveIds live_ids() const noexcept;
  void schedule_shutdown() noexcept;
  void shutdown();

  // Session IO, timers, polls, spawn & completion (engine_session_io.cpp)
  void cancel_timer(SessionView s, TimerKind kind);
  ::pal::shell::io::TimerCreateOutcome reset_deadline(SessionView s);
  static void advance_observation(SessionView session) noexcept;
  Snapshot snapshot(SessionView s, RequestIdentity request, bool initial = false);
  static void close_poll(Poll* poll);
  static void close_timer(Timer* timer);
  ::pal::shell::io::TimerCreateOutcome timer(SessionView s, TimerKind kind, id_t ms, RequestIdentity request = {}, bool initial = false);
  void capture_output(SessionView s, std::span<const char> bytes, bool error_stream);
  ::pal::shell::io::PollArmOutcome arm(Poll* p);
#ifdef _WIN32
  Poll* poll(SessionView s, int fd, bool error);
#else
  PollOutcome poll(SessionView s, int fd, bool error);
#endif
  void poll_arm_failed(SessionView s, Poll* poll, ::pal::shell::io::PollArmFailure failure);
  std::optional<SpawnError> spawn(SessionView s);
  void request_stop(SessionView s) noexcept;
  void settle(SessionView s);
  void complete(SessionView s) noexcept;
  void begin(std::unique_ptr<Session> s);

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
};
} // namespace portal::pal_shell
