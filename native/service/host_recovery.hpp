#pragma once
#include "native/domain/flow_failure.hpp"
#include "file_cancellation.hpp"
#include <executor/uv_executor.h>
#include <lease/lease.hpp>
#include <array>
#include <memory>
#include <limits>
#include <optional>
#include <string>
#include <thread>
#define SM_DEF "native/domain/host_recovery.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::service::host_recovery {
namespace ff = flux_foundry;
namespace cancellation = ::pal::native_v1::execution::file_cancellation;
struct Phase final : jacquard::ShellHostRecovery::Machine<Phase> {
  struct Rules {
    template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Phase&) const noexcept { return true; }
  };
  using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
};
static_assert(Phase::validate_rulebook());
using Id = std::uint64_t;
inline constexpr std::size_t work_capacity = 256, waiter_capacity = 256, capacity = work_capacity + waiter_capacity;
enum class Outcome : int { success, retryable, permanent, cancelled, unavailable };
enum class Stage : unsigned { queued, offered, in_flight, waiting, draining, closing, joined, parked };
class Service;
struct Reply {
  int code = 0;
  Id ticket = 0;
  Stage stage = Stage::queued;
  unsigned attempt = 0;
  Outcome outcome = Outcome::success;
  Service* publication = nullptr; // Pinned Portal receiver, synchronous compensation only.
};
inline void require(bool condition) noexcept {
  if(!condition) std::abort();
}
// An owning FF endpoint. Its intrusive reference is the awaitable's own
// retain/release authority; no borrowed mutable record escapes the owner.
struct Endpoint {
  virtual void retain_endpoint() noexcept = 0;
  virtual void release_endpoint() noexcept = 0;
  virtual Reply inspect() const noexcept = 0;
  virtual Reply claim() noexcept = 0;
  virtual int feedback(unsigned, Outcome) noexcept = 0;
  virtual void wake() noexcept = 0;
  virtual void notify() noexcept = 0;

protected:
  ~Endpoint() = default;
};
class Handle {
  Endpoint* value_ = nullptr;

public:
  Handle() = default;
  explicit Handle(Endpoint* value) noexcept : value_(value) {
    if(value_) value_->retain_endpoint();
  }
  Handle(Handle const& other) noexcept : Handle(other.value_) {}
  Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
  Handle& operator=(Handle other) noexcept {
    std::swap(value_, other.value_);
    return *this;
  }
  ~Handle() {
    if(value_) value_->release_endpoint();
  }
  explicit operator bool() const noexcept { return value_ != nullptr; }
  Reply inspect() const noexcept { return value_->inspect(); }
  Reply claim() noexcept { return value_->claim(); }
  int feedback(unsigned attempt, Outcome outcome) noexcept { return value_->feedback(attempt, outcome); }
  void wake() noexcept { value_->wake(); }
  void notify() noexcept { value_->notify(); }
};
struct Route {
  // Mandatory completion ABI route. The service drains every FF invocation
  // and uv_close callback before destroying this stable Lease root.
  void* service;
  void (*publish)(void*, Id, Handle) noexcept;
  void (*complete)(void*, Id, Outcome, unsigned) noexcept;
};
using RouteReader = decltype(std::declval<lease::access::exclusive_access<Route> const&>().borrow_ro());
struct State {
  Phase phase;
  unsigned attempts = 0;
  unsigned delay_unit;
  unsigned maximum;
  bool waiter, initially_ready;
  bool periodic = false;
  Outcome outcome = Outcome::success;
  unsigned deadline_ms = 0; // Optional bounded read wait; same Park/Notify/Join relation.
};
struct Job {
  uv_loop_t* loop;
  Id ticket;
  RouteReader route;
  std::unique_ptr<State> owner;
  lease::access::exclusive_access<State> access;
  Job(uv_loop_t* loop, Id id, RouteReader route, std::unique_ptr<State> state)
      : loop(loop), ticket(id), route(std::move(route)), owner(std::move(state)), access(lease::access::make_rw(*owner)) {}
  Job(Job&&) noexcept = default;
};
using Result = ff::result_t<Job, domain::FlowFailure>;
class Awaitable final : public ff::awaitable_base<Awaitable, Job, domain::FlowFailure>, public Endpoint {
  using Base = ff::awaitable_base<Awaitable, Job, domain::FlowFailure>;
  Job job_;
  uv_timer_t timer_{};
  static Stage stage(Phase::State state) noexcept {
    switch(state) {
    case Phase::State::Offered:
      return Stage::offered;
    case Phase::State::InFlight:
      return Stage::in_flight;
    case Phase::State::Waiting:
      return Stage::waiting;
    case Phase::State::Draining:
      return Stage::draining;
    case Phase::State::Closing:
      return Stage::closing;
    case Phase::State::Joined:
      return Stage::joined;
    case Phase::State::Parked:
      return Stage::parked;
    }
    std::abort();
  }
  void finish() noexcept {
    uv_timer_stop(&timer_);
    uv_close(reinterpret_cast<uv_handle_t*>(&timer_), [](uv_handle_t* handle) noexcept {
      auto* self = static_cast<Awaitable*>(handle->data);
      self->job_.access.write([](State& state) noexcept { require(state.phase.template dispatch<Phase::Event::Join>()); });
      self->resume(Result(ff::value_tag, std::move(self->job_)));
      self->release(); // Physical timer close, after the final FF receiver.
    });
  }

public:
  using async_result_type = Result;
  static constexpr bool support_cancel = true;
  explicit Awaitable(Result&& input) noexcept : job_(std::move(input).value()) {}
  bool available() const noexcept { return true; }
  void retain_endpoint() noexcept override { retain(); }
  void release_endpoint() noexcept override { release(); }
  Reply inspect() const noexcept override {
    return job_.access.borrow_ro().read(
        [this](State const& state) noexcept { return Reply{0, job_.ticket, stage(state.phase.state()), state.attempts, state.outcome}; });
  }
  Reply claim() noexcept override {
    auto result = job_.access.write([this](State& state) noexcept {
      if(state.phase.state() == Phase::State::Offered && state.attempts == std::numeric_limits<unsigned>::max()) {
        state.outcome = Outcome::unavailable;
        require(state.phase.template dispatch<Phase::Event::Cancel>());
        return Reply{6, job_.ticket, Stage::closing, state.attempts, state.outcome};
      }
      if(!state.phase.template dispatch<Phase::Event::Claim>()) return Reply{7, job_.ticket};
      ++state.attempts;
      return Reply{0, job_.ticket, Stage::in_flight, state.attempts};
    });
    if(result.code == 6) finish();
    return result;
  }
  int feedback(unsigned attempt, Outcome outcome) noexcept override {
    auto action = job_.access.write([=](State& state) mutable noexcept {
      if(attempt != state.attempts || (state.phase.state() != Phase::State::InFlight && state.phase.state() != Phase::State::Draining)) return -1;
      if(state.phase.state() == Phase::State::Draining) outcome = Outcome::cancelled;
      state.outcome = outcome;
      if((state.periodic && (outcome == Outcome::success || outcome == Outcome::retryable)) ||
         (outcome == Outcome::retryable && state.attempts < state.maximum)) {
        require(state.phase.template dispatch<Phase::Event::Retry>());
        return 1;
      }
      require(state.phase.template dispatch<Phase::Event::Finish>());
      return 0;
    });
    if(action < 0) return 8;
    if(action == 0) finish();
    else {
      const auto delay = job_.access.borrow_ro().read([](State const& state) noexcept -> Id {
        return state.periodic ? state.delay_unit : (Id{1} << (state.attempts - 1)) * state.delay_unit * (800 + uv_hrtime() % 401) / 1000;
      });
      // uv_now is cached while a host callback awaits. Its elapsed time must
      // not consume the interval/backoff that starts after actual return.
      uv_update_time(job_.loop);
      const int code = uv_timer_start(&timer_, [](uv_timer_t* timer) noexcept { static_cast<Awaitable*>(timer->data)->wake(); }, delay, 0);
      if(code) {
        job_.access.write([](State& state) noexcept {
          state.outcome = Outcome::unavailable;
          require(state.phase.template dispatch<Phase::Event::Cancel>());
        });
        finish();
      }
    }
    return 0;
  }
  void wake() noexcept override {
    bool waiting = job_.access.write([](State& state) noexcept { return state.phase.template dispatch<Phase::Event::Wake>(); });
    if(waiting) uv_timer_stop(&timer_);
  }
  void notify() noexcept override {
    auto notified = job_.access.write([](State& state) noexcept { return state.phase.template dispatch<Phase::Event::Notify>(); });
    if(notified) finish();
  }
  void cancel() noexcept {
    auto closing = job_.access.write([](State& state) noexcept {
      if(!state.phase.template dispatch<Phase::Event::Cancel>()) return false;
      state.outcome = Outcome::cancelled;
      return state.phase.state() == Phase::State::Closing;
    });
    if(closing) finish();
  }
  // FF cancellation requests host cancellation; completion waits for the
  // accepted host call and the physical uv timer close to join.
  struct Delegate : Base::access_delegate {
    Awaitable* operation;
    void provide_cancel_handler(ff::detail::flow_async_cancel_handler_t* handler, ff::detail::flow_async_notify_handler_dropped_t* dropped,
                                ff::detail::flow_async_cancel_param_t* parameter) noexcept {
      operation->retain();
      *parameter = operation;
      *handler = [](void* value, ff::cancel_kind) noexcept { static_cast<Awaitable*>(value)->cancel(); };
      *dropped = [](void* value) noexcept { static_cast<Awaitable*>(value)->release(); };
    }
  };
  using access_delegate = Delegate;
  Delegate delegate() noexcept { return {Base::delegate(), this}; }
  int submit() noexcept {
    const int code = uv_timer_init(job_.loop, &timer_);
    if(code) return code;
    retain();
    timer_.data = this;
    auto parked = job_.access.write([](State& state) noexcept {
      if(state.waiter) require(state.phase.template dispatch<Phase::Event::Park>());
      return state.waiter && state.initially_ready;
    });
    job_.route.read([this](Route const& route) noexcept { route.publish(route.service, job_.ticket, Handle(this)); });
    if(parked) notify();
    else {
      const auto delay = job_.access.borrow_ro().read([](State const& state) noexcept {
        return state.waiter && state.phase.state() == Phase::State::Parked ? state.deadline_ms : 0;
      });
      if(delay) {
        uv_update_time(job_.loop);
        const int armed = uv_timer_start(&timer_, [](uv_timer_t* timer) noexcept { static_cast<Awaitable*>(timer->data)->notify(); }, delay, 0);
        if(armed) cancel();
      }
    }
    return 0;
  }
};
inline auto blueprint(ff::uv_executor* executor) {
  return ff::make_blueprint<Job, domain::FlowFailure>() | ff::via(executor) | ff::await<Awaitable>(executor) | ff::end();
}
using Blueprint = decltype(blueprint(nullptr));
struct Receiver {
  using value_type = Result;
  RouteReader route;
  Id ticket;
  cancellation::Control control;
  void emplace(Result&& value) noexcept {
    Outcome outcome = Outcome::unavailable;
    unsigned attempts = 0;
    if(value.has_value()) {
      auto job = std::move(value).value();
      auto settled = job.access.borrow_ro().read([](State const& state) noexcept { return std::pair{state.outcome, state.attempts}; });
      outcome = settled.first;
      attempts = settled.second;
    } else if(cancellation::kind(control) != cancellation::Kind::none) outcome = Outcome::cancelled;
    route.read([this, outcome, attempts](Route const& host) noexcept { host.complete(host.service, ticket, outcome, attempts); });
  }
};
class Service {
  struct Slot {
    Id ticket, predecessor;
    std::string key, identity, scope;
    bool terminal, launched = false, done = false;
    cancellation::Control control;
    Handle endpoint;
    Reply result;
    unsigned maximum;
    bool waiter, initially_ready;
    bool periodic;
  };
  struct Inventory {
    std::array<std::unique_ptr<Slot>, capacity> slots{};
    Id next = 1;
    bool closed = false;
    Slot* find(Id ticket) noexcept {
      for(auto& slot : slots)
        if(slot && slot->ticket == ticket) return slot.get();
      return nullptr;
    }
  };
  const std::thread::id thread_ = std::this_thread::get_id();
  uv_loop_t loop_{};
  std::optional<ff::uv_executor> executor_;
  std::optional<Blueprint> plan_;
  Inventory inventory_;
  lease::access::exclusive_access<Inventory> writer_{lease::access::make_rw(inventory_)};
  Route route_{this,
               [](void* route, Id ticket, Handle handle) noexcept {
                 auto* self = static_cast<Service*>(route);
                 self->writer_.write([&](Inventory& root) noexcept {
                   auto* slot = root.find(ticket);
                   require(slot);
                   slot->endpoint = std::move(handle);
                 });
               },
               [](void* route, Id ticket, Outcome outcome, unsigned attempts) noexcept {
                 auto* self = static_cast<Service*>(route);
                 self->writer_.write([=](Inventory& root) noexcept {
                   auto* slot = root.find(ticket);
                   require(slot);
                   slot->done = true;
                   slot->result = {0, ticket, Stage::joined, attempts, outcome};
                   slot->endpoint = {};
                 });
               }};
  lease::access::exclusive_access<Route> route_owner_{lease::access::make_rw(route_)};
  unsigned delay_unit_;
  int error_ = 0;
  bool initialized_ = false, pumping_ = false;
  bool same_thread() const noexcept { return thread_ == std::this_thread::get_id(); }
  Handle endpoint(Id ticket) {
    return writer_.borrow_ro().read([=](Inventory const& root) noexcept {
      for(auto const& slot : root.slots)
        if(slot && slot->ticket == ticket) return slot->endpoint;
      return Handle{};
    });
  }
  void pump() noexcept {
    if(pumping_) return;
    pumping_ = true;
    for(;;) {
      struct Launch {
        Id ticket = 0;
        cancellation::Control control;
        unsigned maximum = 5;
        bool waiter = false, initially_ready = false;
        bool periodic = false;
      };
      auto launch = writer_.write([](Inventory& root) noexcept {
        for(auto& slot : root.slots)
          if(slot && !slot->launched) {
            auto* previous = root.find(slot->predecessor);
            if(previous && cancellation::kind(slot->control) == cancellation::Kind::none) continue;
            slot->launched = true;
            return Launch{slot->ticket, slot->control, slot->maximum, slot->waiter, slot->initially_ready, slot->periodic};
          }
        return Launch{};
      });
      if(!launch.ticket) break;
      Receiver receiver{route_owner_.borrow_ro(), launch.ticket, launch.control};
      auto state =
          std::unique_ptr<State>(new(std::nothrow) State{Phase{}, 0, delay_unit_, launch.maximum, launch.waiter, launch.initially_ready, launch.periodic});
      if(!state) {
        receiver.emplace(Result(ff::error_tag, domain::FlowFailure{ff::flow_error_code::awaitable_create_failed}));
        continue;
      }
      Job job(&loop_, launch.ticket, route_owner_.borrow_ro(), std::move(state));
      using View = decltype(ff::runner_impl::borrow_blueprint(*plan_));
      ff::flow_runner<Blueprint, Receiver, cancellation::Control, View> runner(ff::runner_impl::borrow_blueprint(*plan_), launch.control, receiver);
      if(!runner(std::move(job))) receiver.emplace(Result(ff::error_tag, domain::FlowFailure{ff::flow_error_code::awaitable_create_failed}));
    }
    pumping_ = false;
  }

public:
  explicit Service(unsigned delay_unit = 1000) : delay_unit_(delay_unit) {
    if(!delay_unit || delay_unit > 1000) {
      error_ = UV_EINVAL;
      return;
    }
    error_ = uv_loop_init(&loop_);
    if(error_) return;
    initialized_ = true;
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    try {
#endif
      executor_.emplace(std::nothrow, &loop_, 1024);
      error_ = executor_->error();
      if(!error_) plan_.emplace(blueprint(&*executor_));
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    } catch(...) {
      error_ = UV_ENOMEM;
      if(executor_) executor_->close();
      uv_run(&loop_, UV_RUN_DEFAULT);
      plan_.reset();
      executor_.reset();
      require(uv_loop_close(&loop_) == 0);
      initialized_ = false;
    }
#endif
  }
  Service(Service const&) = delete;
  ~Service() {
    if(!initialized_) return;
    require(same_thread());
    require(shutdown() == 0);
  }
  int shutdown() {
    if(!same_thread()) return 10;
    if(!initialized_) return 0;
    close();
    // Python retains this facade through each accepted host callback. A live
    // callback must supply feedback before dropping its last owner reference.
    if(pending() != 0) return 7;
    if(executor_) executor_->close();
    uv_run(&loop_, UV_RUN_DEFAULT);
    plan_.reset();
    executor_.reset();
    require(uv_loop_close(&loop_) == 0);
    initialized_ = false;
    return 0;
  }
  int status() const noexcept { return error_; }

protected:
  uv_loop_t* owner_loop() noexcept { return initialized_ && same_thread() ? &loop_ : nullptr; }
  ff::uv_executor* owner_executor() noexcept { return executor_ && same_thread() ? &*executor_ : nullptr; }
  bool owner_thread() const noexcept { return same_thread(); }

public:
  Reply start(std::string key, std::string identity, bool terminal, unsigned maximum = 5, std::string scope = {}) {
    return begin(std::move(key), std::move(identity), terminal, maximum, false, false, std::move(scope), false);
  }
  Reply start_poll(std::string key) { return begin(key, "route-poll", false, 1, false, false, key, true); }
  Reply park(bool ready) { return begin({}, "observation-ready", false, 1, true, ready, {}, false); }

private:
  Reply begin(std::string key, std::string identity, bool terminal, unsigned maximum, bool waiter, bool ready, std::string scope, bool periodic) {
    if(!same_thread()) return {10};
    if(error_) return {7};
    auto result = writer_.write([&](Inventory& root) noexcept {
      if(root.closed) return Reply{9};
      if(!maximum || maximum > 5 || (periodic && key.empty()) || identity.empty() || key.size() > 4096 || identity.size() > 4096 ||
         key.find('\0') != std::string::npos || identity.find('\0') != std::string::npos || scope.size() > 4096 || scope.find('\0') != std::string::npos)
        return Reply{1};
      Slot* previous = nullptr;
      std::size_t empty = root.slots.size();
      for(std::size_t i = 0; i < root.slots.size(); ++i) {
        auto& slot = root.slots[i];
        if(!slot) {
          if((i >= work_capacity) == waiter) empty = i;
          continue;
        }
        if(!key.empty() && slot->key == key && (!previous || slot->ticket > previous->ticket)) previous = slot.get();
      }
      if(previous && previous->periodic == periodic && (terminal || previous->identity == identity) &&
         (!periodic || (!previous->done && cancellation::kind(previous->control) == cancellation::Kind::none)))
        return Reply{0, previous->ticket};
      if(empty == root.slots.size()) return Reply{5};
      if(!root.next) return Reply{6};
      auto control = cancellation::make();
      if(!control) return Reply{5};
      auto ticket = root.next;
      auto slot = std::unique_ptr<Slot>(new(std::nothrow) Slot{ticket,
                                                               previous ? previous->ticket : 0,
                                                               std::move(key),
                                                               std::move(identity),
                                                               std::move(scope),
                                                               terminal,
                                                               false,
                                                               false,
                                                               std::move(control),
                                                               {},
                                                               {},
                                                               maximum,
                                                               waiter,
                                                               ready,
                                                               periodic});
      if(!slot) return Reply{5};
      ++root.next;
      root.slots[empty] = std::move(slot);
      return Reply{0, ticket, Stage::queued, 0, Outcome::success, this};
    });
    if(!result.code) pump();
    return result;
  }

public:
  Reply inspect(Id ticket) {
    if(!same_thread()) return {10};
    auto handle = endpoint(ticket);
    if(handle) return handle.inspect();
    return writer_.borrow_ro().read([=](Inventory const& root) noexcept {
      for(auto const& slot : root.slots)
        if(slot && slot->ticket == ticket) return slot->done ? slot->result : Reply{0, ticket};
      return Reply{2};
    });
  }
  Reply claim(Id ticket) {
    if(!same_thread()) return {10};
    auto handle = endpoint(ticket);
    return handle ? handle.claim() : Reply{2};
  }
  int accept(Id ticket) { return claim(ticket).code; }
  int current(Id ticket, unsigned attempt) {
    if(!same_thread()) return 10;
    auto handle = endpoint(ticket);
    if(!handle) return 2;
    const auto reply = handle.inspect();
    if(reply.stage != Stage::in_flight || reply.attempt != attempt) return 7;
    return writer_.borrow_ro().read([=](Inventory const& root) noexcept {
      for(auto const& slot : root.slots)
        if(slot && slot->ticket == ticket) return cancellation::kind(slot->control) == cancellation::Kind::none ? 0 : 7;
      return 2;
    });
  }
  int abandon(Id ticket) {
    if(!same_thread()) return 10;
    (void)cancel(ticket);
    (void)drive();
    return retire(ticket);
  }
  int feedback(Id ticket, unsigned attempt, unsigned outcome) {
    if(!same_thread()) return 10;
    if(outcome > static_cast<unsigned>(Outcome::unavailable)) return 1;
    auto handle = endpoint(ticket);
    return handle ? handle.feedback(attempt, static_cast<Outcome>(outcome)) : 2;
  }
  int cancel(Id ticket) {
    if(!same_thread()) return 10;
    auto control = writer_.borrow_ro().read([=](Inventory const& root) noexcept {
      for(auto const& slot : root.slots)
        if(slot && slot->ticket == ticket && !slot->done) return slot->control;
      return cancellation::Control{};
    });
    if(!control) return 2;
    control->cancel();
    pump();
    return 0;
  }
  int wake(Id ticket) {
    if(!same_thread()) return 10;
    auto handle = endpoint(ticket);
    if(!handle) return 2;
    handle.wake();
    return 0;
  }
  int signal(bool ready) {
    if(!same_thread()) return 10;
    if(!ready) return 0;
    auto handles = writer_.borrow_ro().read([](Inventory const& root) noexcept {
      std::array<Handle, waiter_capacity> result{};
      std::size_t count = 0;
      for(auto const& slot : root.slots)
        if(slot && slot->waiter && slot->endpoint) result[count++] = slot->endpoint;
      return result;
    });
    for(auto& handle : handles)
      if(handle) handle.notify();
    return 0;
  }
  int retire(Id ticket) {
    if(!same_thread()) return 10;
    auto code = writer_.write([=](Inventory& root) noexcept {
      for(auto& slot : root.slots)
        if(slot && slot->ticket == ticket) {
          if(!slot->done) return 7;
          slot.reset();
          return 0;
        }
      return 2;
    });
    if(!code) pump();
    return code;
  }
  int drive() {
    if(!same_thread()) return 10;
    if(error_) return 7;
    if(!initialized_) return 0;
    uv_run(&loop_, UV_RUN_NOWAIT);
    pump();
    return 0;
  }
  int timeout() {
    if(!same_thread()) return -2;
    if(error_ || !initialized_) return -1;
    uv_update_time(&loop_);
    return uv_backend_timeout(&loop_);
  }
  int cancel_scope(std::string scope) {
    if(!same_thread()) return 10;
    if(scope.empty()) return 1;
    auto ids = writer_.borrow_ro().read([&](Inventory const& root) noexcept {
      std::array<Id, work_capacity> result{};
      std::size_t count = 0;
      for(auto const& slot : root.slots)
        if(slot && !slot->waiter && slot->scope == scope && !slot->done) result[count++] = slot->ticket;
      return result;
    });
    for(auto id : ids)
      if(id) (void)cancel(id);
    return 0;
  }
  int active() const {
    if(!same_thread()) return -10;
    return writer_.borrow_ro().read([](Inventory const& root) noexcept {
      int result = 0;
      for(auto const& slot : root.slots)
        if(slot && !slot->waiter) ++result;
      return result;
    });
  }
  int pending() const {
    if(!same_thread()) return -10;
    return writer_.borrow_ro().read([](Inventory const& root) noexcept {
      unsigned count = 0;
      for(auto const& slot : root.slots)
        if(slot && !slot->done) ++count;
      return count;
    });
  }
  int close() {
    if(!same_thread()) return 10;
    auto tickets = writer_.write([](Inventory& root) noexcept {
      root.closed = true;
      std::array<Id, capacity> ids{};
      std::size_t n = 0;
      for(auto& slot : root.slots)
        if(slot && !slot->done) ids[n++] = slot->ticket;
      return ids;
    });
    for(auto id : tickets)
      if(id) cancel(id);
    if(!error_) drive();
    return 0;
  }
};
}
