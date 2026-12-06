#pragma once
#include "logical_state.hpp"
#include "file_registry.hpp"
#include "file_registry_scope.hpp"
#include "file_commit_awaitable.hpp"
#include "file_io_awaitable.hpp"
#include "file_read_service.hpp"
#include "file_text_awaitable.hpp"
#include "file_mutation_service.hpp"
#include "file_helper_intents.hpp"
#ifndef _WIN32
#include "file_execution_bindings.hpp"
#endif
#include "detail/blocking_replies.hpp"
#include "native/io/owner_thread.hpp"
#include "native/domain/file_logical_lane.hpp"
#include <executor/uv_executor.h>
#include <utility/close_gate.h>
#include <atomic>
#include <cstdio>
#include <latch>
#include <optional>
#include <utility>
namespace pal::shell::service {
namespace file_logical = ::pal::native_v1::execution::logical;
namespace file_registry = ::pal::native_v1::execution::file_registry;
#ifndef _WIN32
namespace file_execution = ::pal::native_v1::execution::file_execution;
#endif
// The shared Pal reducer is mutated only by this FF owner. The synchronous
// Portal compatibility caller waits on a lane-owned stamped receipt; the
// owner never waits, invokes Python, or borrows the caller's stack.
class FileLogicalLane final {
  using Code = file_logical::Code;
  using Phase = domain::FileLogicalLanePhase;
  using Executor = flux_foundry::uv_executor;
  using ReplyPool = ::pal::native_v1::detail::BlockingReplies<32, 1024>;
  using Cell = ::pal::native_v1::execution::OwnerCell<file_logical::StorePool>;

public:
  enum class InitStage { none, capacity, replies, thread, loop, executor, authority };
  struct InitFailure {
    InitStage stage;
    int code;
  };

private:
#ifndef _WIN32
  template <class> friend struct file_execution::Bindings;
#endif
  ReplyPool replies_;
  const unsigned capacity_;
  uv_loop_t loop_{};
  std::optional<Executor> executor_;
  std::optional<Cell> stores_;
  std::optional<::pal::native_v1::execution::OwnerCell<file_registry::Registry>> registry_;
  std::optional<::pal::native_v1::execution::file_scope::Boundary> file_scope_;
  std::optional<::pal::native_v1::execution::OwnerCell<::pal::native_v1::execution::file_mutation::Intents>> file_helpers_;
#ifndef _WIN32
  std::optional<file_execution::Service> file_execution_;
#endif
  flux_foundry::detail::close_gate reply_callers_;
  io::OwnerThread thread_;
  uv_thread_t owner_thread_{};
  std::latch ready_{1}, joined_{1};
  flux_foundry::detail::close_gate callers_;
  std::atomic<bool> joining_{false}, scheduled_{false}, running_{false};
  std::atomic<Code> health_{Code::closed}; // Inspection only; phase_ owns admission on the lane.
  Code init_ = Code::allocation_failed, close_ = Code::ok;
  InitFailure failure_{InitStage::replies, 0};
  Phase phase_;
  static void require(bool value) noexcept {
    if(!value) std::terminate();
  }
  bool on_owner() const noexcept {
    if(!running_.load(std::memory_order_acquire)) return false;
    auto caller = uv_thread_self();
    return uv_thread_equal(&caller, &owner_thread_) != 0;
  }
  void run() noexcept {
    owner_thread_ = uv_thread_self();
    if(const int code = uv_loop_init(&loop_)) {
      init_ = Code::unavailable;
      failure_ = {InitStage::loop, code};
      ready_.count_down();
      return;
    }
    try {
      executor_.emplace(std::nothrow, &loop_, 256);
      if(executor_->error()) {
        init_ = Code::unavailable;
        failure_ = {InitStage::executor, executor_->error()};
      } else {
        failure_ = {InitStage::authority, 0};
        stores_.emplace();
        file_helpers_.emplace();
        registry_.emplace();
        file_scope_.emplace(capacity_);
#ifndef _WIN32
        file_execution_.emplace(file_execution::Bindings<FileLogicalLane>::make(
            {this,
             [](void* route, file_execution::Ticket task) noexcept {
               auto* owner = static_cast<FileLogicalLane*>(route);
               owner->file_execution_->progress(task);
               owner->file_execution_->pump();
             },
             [](void* route) noexcept { static_cast<FileLogicalLane*>(route)->finish_call(); }},
            &loop_, &*executor_, [](void* route) noexcept { return static_cast<FileLogicalLane*>(route)->status(); },
            [](void* route) noexcept { return static_cast<FileLogicalLane*>(route)->callers_.try_acquire(); },
            [](void* route) noexcept { return static_cast<FileLogicalLane*>(route)->reply_callers_.try_acquire(); },
            [](void* route) noexcept {
              auto* owner = static_cast<FileLogicalLane*>(route);
              owner->reply_callers_.release();
              owner->schedule_close();
            }));
#endif
      }
    } catch(const std::bad_alloc&) { failure_ = {executor_ ? InitStage::authority : InitStage::executor, 0}; }
    if(!stores_ || !registry_ || !file_scope_ || !*file_scope_
#ifndef _WIN32
       || !file_execution_
#endif
    ) {
#ifndef _WIN32
      file_execution_.reset();
#endif
      file_scope_.reset();
      registry_.reset();
      file_helpers_.reset();
      stores_.reset();
      if(executor_) executor_->close();
      uv_run(&loop_, UV_RUN_DEFAULT);
      executor_.reset();
      require(uv_loop_close(&loop_) == 0);
      ready_.count_down();
      return;
    }
    init_ = Code::ok;
    failure_ = {InitStage::none, 0};
    health_.store(Code::ok, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    ready_.count_down();
    uv_run(&loop_, UV_RUN_DEFAULT);
    // Late Portal calls still inspect the closed transport admission gates.
    // Retire its stable inventory with the facade, after the owner has joined.
    file_scope_.reset();
    registry_.reset();
    file_helpers_.reset();
    stores_.reset();
    executor_.reset();
    require(uv_loop_close(&loop_) == 0);
    running_.store(false, std::memory_order_release);
  }
  void schedule_close() noexcept {
    // request_close(true) holds the final publication ticket. Only after
    // all callers have consumed their receipts may one producer touch the
    // executor for the final close task. No poll/sleep or owner wait.
    if(!callers_.closing() || callers_.pending() != 1) return;
    // Completion ingress remains available for already accepted helper work
    // during close. Close its gate only after all operation pins have joined.
    if(!reply_callers_.closing()) (void)reply_callers_.request_close(true);
    if(reply_callers_.pending() != 1 || scheduled_.exchange(true)) return;
    Executor::task_t task([this]() noexcept {
      require(phase_.close());
      close_ = stores_->write([this](file_logical::StorePool& pool) {
        auto closed = registry_->write([&pool](file_registry::Registry& value) { return value.close(pool); });
        if(closed.code != Code::ok || closed.value != file_registry::Error::none) return Code::indeterminate;
        return pool.close_all();
      });
      require(phase_.join());
      health_.store(Code::closed, std::memory_order_release);
      reply_callers_.release();
      callers_.release();
      executor_->close();
    });
    require(executor_->try_dispatch_batch(&task, 1) == 1);
  }
  void finish_call() noexcept {
    callers_.release();
    schedule_close();
  }

  template <class F> auto with_file_authority(F function) {
    return stores_->write([&](file_logical::StorePool& stores) {
      return registry_->write(
          [&](file_registry::Registry& registry) { return file_helpers_->write([&](auto& helpers) { return function(stores, registry, helpers); }); });
    });
  }

public:
  explicit FileLogicalLane(unsigned capacity = 32) noexcept : replies_(capacity && capacity <= 32 ? capacity : 0), capacity_(capacity) {
    if(!capacity || capacity > 32) {
      init_ = Code::invalid;
      failure_ = {InitStage::capacity, 0};
      return;
    }
    if(!replies_) return;
    if(auto failure = thread_.start([](void* value) { static_cast<FileLogicalLane*>(value)->run(); }, this)) {
      init_ = Code::unavailable;
      failure_ = {InitStage::thread, failure->code};
      return;
    }
    ready_.wait();
  }
  FileLogicalLane(const FileLogicalLane&) = delete;
  FileLogicalLane& operator=(const FileLogicalLane&) = delete;
  ~FileLogicalLane() {
    if(const auto code = close(); code != Code::ok) std::fprintf(stderr, "shared file authority retirement unconfirmed: %d\n", static_cast<int>(code));
  }
  Code status() const noexcept { return init_ == Code::ok ? health_.load(std::memory_order_acquire) : init_; }
  InitFailure init_failure() const noexcept { return failure_; }
#ifndef _WIN32
  file_execution::Submission file_registry_submit(file_execution::Request request) noexcept {
    if(init_ != Code::ok) return {init_};
    if(on_owner()) return {Code::invalid};
    return file_execution_->submit(std::move(request));
  }
  file_logical::Receipt<file_execution::Output> file_registry_take(file_execution::Ticket ticket) noexcept {
    if(init_ != Code::ok) return {init_};
    return file_execution_->take(ticket);
  }
  file_logical::Status file_registry_feedback(file_execution::Feedback input) noexcept {
    if(init_ != Code::ok) return {init_};
    return file_execution_->feedback(std::move(input));
  }
#endif
  file_logical::Status file_registry_cancel(file_registry::Cancel request) noexcept {
    return call<file_logical::Status>([this, request = std::move(request)](file_logical::StorePool&) {
      auto result = registry_->write([&](file_registry::Registry& registry) { return registry.cancel(request); });
#ifndef _WIN32
      if(result.code == Code::ok && !result.value) result.value = file_execution_->cancel(request);
#endif
      return result;
    });
  }
  file_logical::Receipt<::pal::native_v1::execution::GateSnapshot> file_scope_snapshot() noexcept {
    return call<file_logical::Receipt<::pal::native_v1::execution::GateSnapshot>>(
        [this](file_logical::StorePool&) { return file_logical::Receipt<::pal::native_v1::execution::GateSnapshot>{Code::ok, file_scope_->snapshot()}; });
  }
  file_logical::Receipt<file_logical::StoreNumber> logical_create() noexcept {
    return call<file_logical::Receipt<file_logical::StoreNumber>>([](file_logical::StorePool& pool) { return pool.create(); });
  }
  template <class F> Code with_registry_scope(F function) {
    if(init_ != Code::ok) return init_;
    if(on_owner()) return Code::invalid;
    if(!callers_.try_acquire()) return Code::closed;
    struct Pin {
      FileLogicalLane* owner;
      ~Pin() { owner->finish_call(); }
    } pin{this};
    auto access = file_scope_->acquire(&*executor_, {this, [](void* value) noexcept { return static_cast<FileLogicalLane*>(value)->callers_.closing(); },
                                                     [](void* value) noexcept {
                                                       auto* owner = static_cast<FileLogicalLane*>(value);
                                                       if(owner->phase_.state() == Phase::State::Open) require(owner->phase_.fault());
                                                       owner->health_.store(Code::indeterminate, std::memory_order_release);
                                                     }});
    if(access.code != Code::ok) return access.code;
    function();
    return Code::ok;
  }
  template <class R, class F> R file_registry_call(F function) noexcept {
    return call<R>([this, function = std::move(function)](file_logical::StorePool& pool) mutable {
      return registry_->write([&pool, function = std::move(function)](file_registry::Registry& value) mutable { return function(value, pool); });
    });
  }
  file_logical::Receipt<::pal::native_v1::execution::file_commit::Result>
  file_registry_commit(::pal::native_v1::execution::file_commit::Request request) noexcept {
    return file_backend_call<::pal::native_v1::execution::file_commit::Operation>(std::move(request));
  }
  file_logical::Receipt<::pal::native_v1::execution::file_io::Result> file_registry_io(::pal::native_v1::execution::file_io::Request request) noexcept {
    return file_backend_call<::pal::native_v1::execution::file_io::Operation>(std::move(request));
  }
  ::pal::native_v1::execution::file_cancellation::Control file_registry_controller() const noexcept {
    return ::pal::native_v1::execution::file_scope::Boundary::controller(this);
  }
  template <class Operation> file_logical::Receipt<typename Operation::Result> file_backend_call(typename Operation::Request request) noexcept {
    namespace backend = ::pal::native_v1::execution::file_backend;
    using R = file_logical::Receipt<typename Operation::Result>;
    return file_scope_call<R>([this, request = std::move(request), control = file_registry_controller()](auto sink) mutable noexcept {
      backend::start<Operation>(&loop_, std::move(request), backend::Receiver<Operation, decltype(sink)>{std::move(sink)}, control);
    });
  }
  file_logical::Receipt<::pal::native_v1::execution::file_text::Result> file_registry_text(::pal::native_v1::execution::file_text::Request request) noexcept {
    return file_backend_call<::pal::native_v1::execution::file_text::Operation>(std::move(request));
  }
  file_logical::Receipt<::pal::native_v1::execution::file_read::Result>
  file_registry_read_view(::pal::native_v1::execution::file_read::Request request) noexcept {
    namespace read = ::pal::native_v1::execution::file_read;
    using R = file_logical::Receipt<read::Result>;
    return file_scope_call<R>([this, request = std::move(request), control = file_registry_controller()](auto sink) mutable noexcept {
      auto check = [this](read::Request const& request) {
        return stores_
            ->read([&](file_logical::StorePool const& pool) {
              return pool.inspect<file_logical::Status>(request.store, [&](file_logical::Store const& store) {
                auto code = read::preflight(store, request);
                return file_logical::Status{code, code == Code::ok};
              });
            })
            .code;
      };
      auto authorize = [this](read::Source const& source) {
        return stores_->read([&](file_logical::StorePool const& pool) {
          return pool.inspect<file_logical::Receipt<read::Authorization>>(source.request.store,
                                                                          [&](file_logical::Store const& store) { return read::authorize(store, source); });
        });
      };
      auto publish = [this](read::Result const& result) {
        return stores_->write([&](file_logical::StorePool& pool) {
          return pool.apply<file_logical::Status>(result.source.request.store, [&](file_logical::Store& store) { return read::publish(store, result); });
        });
      };
      read::start(&loop_, std::move(request), std::move(check), std::move(authorize), std::move(publish), std::move(sink), control);
    });
  }
  file_logical::Receipt<::pal::native_v1::execution::file_mutation::Result>
  file_registry_mutation(::pal::native_v1::execution::file_mutation::Request request) noexcept {
    namespace mutation = ::pal::native_v1::execution::file_mutation;
    using R = file_logical::Receipt<mutation::Result>;
    return file_scope_call<R>([this, request = std::move(request), control = file_registry_controller()](auto sink) mutable noexcept {
      auto authorize = [this](mutation::Context& value) {
        return stores_->read([&](file_logical::StorePool const& pool) {
          return pool.inspect<file_logical::Status>(value.request.store, [&](file_logical::Store const& store) { return mutation::authorize(store, value); });
        });
      };
      auto admit = [this](mutation::Context& value) {
        return stores_->read([&](file_logical::StorePool const& pool) {
          return pool.inspect<file_logical::Status>(value.request.store, [&](file_logical::Store const& store) { return mutation::admit(store, value); });
        });
      };
      auto publish = [this](mutation::Context& value) {
        return stores_->write([&](file_logical::StorePool& pool) {
          return pool.apply<file_logical::Status>(value.request.store, [&](file_logical::Store& store) { return mutation::publish(store, value); });
        });
      };
      auto retained = [this, sink = std::move(sink)](R output) mutable noexcept {
        if(output.value.context && output.value.context->effect.work_started) {
          auto const& result = *output.value.context;
          registry_->write([&](file_registry::Registry& registry) noexcept {
            return registry.retain_effect(result.request.store, {result.effect, static_cast<std::uint64_t>(result.failure), result.owner_code,
                                                                 result.plan.after_digest, result.plan.total});
          });
        }
        sink(std::move(output));
      };
      mutation::start(&loop_, std::move(request), std::move(authorize), std::move(admit), std::move(publish), std::move(retained), control);
    });
  }
  void retain_mutation(::pal::native_v1::execution::file_mutation::Context const& result, bool confirmed = false) noexcept {
    if(!confirmed && !result.effect.work_started) return;
    registry_->write([&](file_registry::Registry& registry) noexcept {
      return registry.retain_effect(
          result.request.store, {result.effect, static_cast<std::uint64_t>(result.failure), result.owner_code, result.plan.after_digest, result.plan.total});
    });
  }
  file_logical::Receipt<::pal::native_v1::execution::file_mutation::Prepared>
  file_registry_helper_prepare(::pal::native_v1::execution::file_mutation::Request request) noexcept {
    namespace mutation = ::pal::native_v1::execution::file_mutation;
    using R = file_logical::Receipt<mutation::Prepared>;
    return file_scope_call<R>([this, request = std::move(request), control = file_registry_controller()](auto sink) mutable noexcept {
      auto authorization = [this](mutation::Context& value) {
        return stores_->read([&](file_logical::StorePool const& pool) {
          return pool.inspect<file_logical::Status>(value.request.store, [&](file_logical::Store const& store) { return mutation::authorize(store, value); });
        });
      };
      auto admission = [this](mutation::Context& value) {
        return stores_->read([&](file_logical::StorePool const& pool) {
          return pool.inspect<file_logical::Status>(value.request.store, [&](file_logical::Store const& store) { return mutation::admit(store, value); });
        });
      };
      auto prepared = [this, sink, control](file_logical::Receipt<mutation::Result> input) mutable noexcept {
        if(input.code != Code::ok) {
          sink(R{input.code});
          return;
        }
        auto held = file_helpers_->write([&](mutation::Intents& intents) { return intents.hold(std::move(input.value), control); });
        if(held.code == Code::ok && held.value.intent) {
          file_helpers_->read([&](mutation::Intents const& intents) {
            return intents.inspect(held.value.intent, [this](mutation::Context const& value) { retain_mutation(value); });
          });
        }
        sink(std::move(held));
      };
      mutation::prepare(&loop_, std::move(request), std::move(authorization), std::move(admission), std::move(prepared), control);
    });
  }
  file_logical::Receipt<::pal::native_v1::execution::file_mutation::Claimed> file_registry_helper_claim(std::uint64_t intent) noexcept {
    namespace mutation = ::pal::native_v1::execution::file_mutation;
    using R = file_logical::Receipt<mutation::Claimed>;
    if(!file_registry_controller()) return {Code::invalid};
    return call<R>([this, intent, control = file_registry_controller()](file_logical::StorePool& pool) mutable noexcept {
      auto admission = [&](mutation::Context& value) {
        return pool.inspect<file_logical::Status>(value.request.store, [&](file_logical::Store const& store) { return mutation::admit(store, value); });
      };
      auto claimed = file_helpers_->write([&](mutation::Intents& intents) { return intents.claim(intent, control, admission); });
      if(claimed.code == Code::ok && claimed.value.accepted) {
        file_helpers_->read(
            [&](mutation::Intents const& intents) { return intents.inspect(intent, [this](mutation::Context const& value) { retain_mutation(value); }); });
      }
      return claimed;
    });
  }
  file_logical::Receipt<::pal::native_v1::execution::file_mutation::Result>
  file_registry_helper_finish(::pal::native_v1::execution::file_mutation::HelperCompletion completion) noexcept {
    namespace mutation = ::pal::native_v1::execution::file_mutation;
    using R = file_logical::Receipt<mutation::Result>;
    if(!file_registry_controller()) return {Code::invalid};
    return call<R>([this, completion, control = file_registry_controller()](file_logical::StorePool& pool) mutable noexcept {
      auto output = file_helpers_->write([&](mutation::Intents& intents) { return intents.finish(completion, control); });
      if(output.code == Code::ok) {
        auto publication = [&](mutation::Context& value) {
          return pool.apply<file_logical::Status>(value.request.store, [&](file_logical::Store& store) { return mutation::publish(store, value); });
        };
        mutation::finalize(output.value, std::move(publication));
        if(output.value.context) retain_mutation(*output.value.context, true);
      }
      return output;
    });
  }
  file_logical::Receipt<std::uint64_t> file_registry_helper_release() noexcept {
    namespace mutation = ::pal::native_v1::execution::file_mutation;
    using R = file_logical::Receipt<std::uint64_t>;
    if(!file_registry_controller()) return {Code::invalid};
    return call<R>([this, control = file_registry_controller()](file_logical::StorePool& pool) mutable noexcept {
      return file_helpers_->write([&](mutation::Intents& intents) -> R {
        return {Code::ok, intents.release(control, [&](mutation::Context& value) noexcept {
                  if(!value.effect.work_started) return;
                  auto publication = [&](mutation::Context& context) {
                    return pool.apply<file_logical::Status>(context.request.store,
                                                            [&](file_logical::Store& store) { return mutation::publish(store, context); });
                  };
                  auto status = mutation::guard(publication, value);
                  if(status.code != Code::ok) value.owner_code = status.code;
                  retain_mutation(value);
                })};
      });
    });
  }
  template <class R, class Start> R file_scope_call(Start start) noexcept {
    if(!file_registry_controller()) return {Code::invalid};
    auto receipt = replies_.try_reserve();
    if(!receipt) return {Code::full};
    try {
      Executor::task_t task([this, ticket = *receipt, start = std::move(start)]() mutable noexcept {
        if(phase_.state() == Phase::State::Quarantined) {
          replies_.complete(ticket, R{Code::indeterminate});
          return;
        }
        auto sink = [this, ticket](R result) noexcept { replies_.complete(ticket, std::move(result)); };
        start(std::move(sink));
      });
      if(executor_->try_dispatch_batch(&task, 1) != 1) {
        replies_.refuse(*receipt);
        return {Code::full};
      }
    } catch(...) {
      replies_.refuse(*receipt);
      return {Code::allocation_failed};
    }
    return replies_.template take<R>(*receipt);
  }
  file_logical::Status logical_retire(file_logical::StoreNumber id) noexcept {
    return call<file_logical::Status>([this, id](file_logical::StorePool& pool) {
#ifndef _WIN32
      if(file_execution_->uses_store(id)) return file_logical::Status{Code::full, false};
#endif
      return pool.retire(id);
    });
  }
  template <class R, class F> R logical_call(file_logical::StoreNumber id, F function) noexcept {
    return call<R>([id, function = std::move(function)](file_logical::StorePool& pool) mutable { return pool.apply<R>(id, std::move(function)); });
  }
  template <class R, class F> R logical_read(file_logical::StoreNumber id, F function) noexcept {
    return call<R>([id, function = std::move(function)](file_logical::StorePool& pool) mutable { return pool.inspect<R>(id, std::move(function)); });
  }
  template <class R, class F> R call(F function) noexcept {
    if(init_ != Code::ok) return {init_};
    if(on_owner()) return {Code::invalid};
    const bool pinned = !file_registry_controller();
    if(pinned && !callers_.try_acquire()) return {Code::closed};
    struct Scope {
      FileLogicalLane* owner;
      bool pinned;
      ~Scope() {
        if(pinned) owner->finish_call();
      }
    } scope{this, pinned};
    auto ticket = replies_.try_reserve();
    if(!ticket) return {Code::full};
    try {
      Executor::task_t task([this, ticket = *ticket, function = std::move(function)]() mutable noexcept {
        if(phase_.state() == Phase::State::Quarantined) {
          replies_.complete(ticket, R{Code::indeterminate});
          return;
        }
        require(phase_.state() == Phase::State::Open);
        try {
          auto result = stores_->write(std::move(function));
          replies_.complete(ticket, std::move(result));
#ifndef _WIN32
          file_execution_->pump();
#endif
        } catch(...) {
          // Existing STL/Lease allocation boundary in the shared reducer.
          // An unknown partial mutation is quarantined, never reported as a
          // successful empty grant, a retryable write, or a Python fallback.
          require(phase_.fault());
          health_.store(Code::indeterminate, std::memory_order_release);
          replies_.complete(ticket, R{Code::indeterminate});
        }
      });
      if(executor_->try_dispatch_batch(&task, 1) != 1) {
        replies_.refuse(*ticket);
        return {Code::full};
      }
    } catch(const std::bad_alloc&) {
      replies_.refuse(*ticket);
      return {Code::allocation_failed};
    }
    return replies_.template take<R>(*ticket);
  }
  Code close() noexcept {
    if(on_owner() || (file_scope_ && file_scope_->inside())) return Code::invalid;
    if(joining_.exchange(true)) {
      joined_.wait();
      return close_;
    }
    if(thread_.joinable()) {
      if(init_ == Code::ok) {
        require(callers_.try_acquire());
        require(callers_.request_close(true));
        Executor::task_t stop([this]() noexcept {
          file_scope_->stop();
#ifndef _WIN32
          file_execution_->stop();
#endif
          callers_.release();
          schedule_close();
        });
        require(executor_->try_dispatch_batch(&stop, 1) == 1);
      }
      thread_.join();
      if(init_ == Code::ok) require(callers_.drained());
    }
    joined_.count_down();
    return close_;
  }
};
}
