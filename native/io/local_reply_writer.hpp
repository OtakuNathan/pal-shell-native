#pragma once
#include "native/domain/reply_writer.hpp"
#include "native/io/local_reply_queue.hpp"
#include "native/io/owner_thread.hpp"
#include <executor/uv_executor.h>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <exception>
#include <latch>
#include <memory>
#include <optional>
#include <variant>
#include <sys/socket.h>

namespace pal::shell::io {
// Output-only writer for an existing private Unix socket. The caller retains
// fd ownership, and must join all other publishers before destroying this
// object. Only the writer lane accesses the poll handle and active frame.
class LocalReplyWriter final {
public:
  using Frame = LocalReplyQueue::Frame;
  enum class InitStage { invalid_limit, allocation, thread, loop, executor, poll };
  struct InitFailure {
    InitStage stage;
    int code = 0;
    const char* diagnostic() const noexcept {
      if(stage == InitStage::invalid_limit) return "reply queue limit must be positive";
      if(stage == InitStage::allocation) return "reply writer allocation failed";
      return uv_strerror(code);
    }
  };
  using CreateOutcome = std::variant<std::unique_ptr<LocalReplyWriter>, InitFailure>;

private:
  using Executor = flux_foundry::uv_executor;
  using Lifetime = domain::ReplyWriterLifetime;
  int fd_;
  Lifetime lifetime_;
  uv_loop_t loop_{};
  uv_poll_t poll_{};
  std::optional<Executor> executor_;
  std::latch ready_{1};
  std::optional<InitFailure> init_failure_;
  OwnerThread writer_;
  std::atomic<bool> wake_pending_{false};
  LocalReplyQueue pending_;
  Frame active_;
  std::size_t offset_ = 0;

  static void require(bool condition) noexcept {
    if(!condition) std::terminate();
  }
  static void poll_ready(uv_poll_t* handle, int status, int) noexcept {
    auto* owner = static_cast<LocalReplyWriter*>(handle->data);
    if(status < 0) owner->stop();
    else owner->drain();
  }
  static void poll_closed(uv_handle_t* handle) noexcept {
    auto* owner = static_cast<LocalReplyWriter*>(handle->data);
    require(owner->lifetime_.handle_closed());
  }
  void close_poll() noexcept {
    uv_poll_stop(&poll_);
    uv_close(reinterpret_cast<uv_handle_t*>(&poll_), poll_closed);
  }
  void notify() noexcept {
    if(wake_pending_.exchange(true, std::memory_order_acq_rel)) return;
    flux_foundry::task_wrapper_sbo task([this]() noexcept {
      // Acquire every publication coalesced into this notification. A
      // publisher after this exchange owns a separate wake.
      wake_pending_.exchange(false, std::memory_order_acq_rel);
      drain();
    });
    if(executor_->try_dispatch_batch(&task, 1) != 1) stop();
  }
  bool take_frame() noexcept {
    active_ = pending_.pop();
    offset_ = 0;
    return !active_.empty();
  }
  void drain() noexcept {
    while(lifetime_.open()) {
      if(active_.empty() && !take_frame()) {
        uv_poll_stop(&poll_);
        return;
      }
      auto count = ::send(fd_, active_.data() + offset_, active_.size() - offset_, MSG_DONTWAIT);
      if(count < 0 && errno == EINTR) continue;
      if(count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        if(uv_poll_start(&poll_, UV_WRITABLE, poll_ready)) stop();
        return;
      }
      if(count <= 0) {
        stop();
        return;
      }
      offset_ += static_cast<std::size_t>(count);
      if(offset_ == active_.size()) {
        active_ = Frame{};
        offset_ = 0;
      }
    }
  }
  // FF's STL allocation is isolated in the exception-enabled dependency TU.
  std::optional<InitFailure> initialize_executor() noexcept;
  void run() noexcept {
    if(const auto code = uv_loop_init(&loop_)) {
      init_failure_ = InitFailure{InitStage::loop, code};
      ready_.count_down();
      return;
    }
    init_failure_ = initialize_executor();
    if(!init_failure_) {
      if(const auto code = uv_poll_init_socket(&loop_, &poll_, fd_))
        init_failure_ = InitFailure{InitStage::poll, code};
    }
    if(init_failure_) {
      if(executor_) executor_->close();
      if(uv_loop_alive(&loop_)) uv_run(&loop_, UV_RUN_DEFAULT);
      require(uv_loop_close(&loop_) == 0);
      ready_.count_down();
      return;
    }
    poll_.data = this;
    ready_.count_down();
    uv_run(&loop_, UV_RUN_DEFAULT);
    require(lifetime_.state() == Lifetime::State::HandleClosed);
    require(uv_loop_close(&loop_) == 0);
  }

  struct Uninitialized {};
  LocalReplyWriter(Uninitialized, int fd, std::size_t limit) noexcept : fd_(fd), pending_(std::nothrow, limit) {}
  std::optional<InitFailure> initialize(std::size_t limit) noexcept {
    if(!limit) return InitFailure{InitStage::invalid_limit};
    if(!pending_.available()) return InitFailure{InitStage::allocation};
    if(auto failure = writer_.start([](void* owner) { static_cast<LocalReplyWriter*>(owner)->run(); }, this))
      return InitFailure{InitStage::thread, failure->code};
    ready_.wait();
    if(init_failure_) writer_.join();
    return init_failure_;
  }

public:
  [[nodiscard]] static CreateOutcome create(int fd, std::size_t limit) noexcept {
    if(!limit) return InitFailure{InitStage::invalid_limit};
    auto owner = std::unique_ptr<LocalReplyWriter>(new(std::nothrow) LocalReplyWriter(Uninitialized{}, fd, limit));
    if(!owner) return InitFailure{InitStage::allocation};
    if(auto failure = owner->initialize(limit)) return *failure;
    return owner;
  }
  LocalReplyWriter(const LocalReplyWriter&) = delete;
  LocalReplyWriter& operator=(const LocalReplyWriter&) = delete;
  ~LocalReplyWriter() {
    if(!writer_.joinable()) return;
    stop();
    writer_.join();
    require(lifetime_.joined());
  }

  // Outcome is connection-level, exactly as the previous reply writer:
  // pressure/invalid frame means disconnect, never pretend delivery succeeded.
  void enqueue(Frame frame) noexcept {
    if(!lifetime_.open()) return;
    if(pending_.push(std::move(frame)) != LocalReplyQueue::PushResult::accepted) {
      stop();
      return;
    }
    notify();
  }
  void stop() noexcept {
    if(!lifetime_.stop()) return;
    ::shutdown(fd_, SHUT_RDWR);
    flux_foundry::task_wrapper_sbo task([this]() noexcept { close_poll(); });
    // At most one queued wake plus this close task. The queue has four
    // slots; only this stop winner requests executor close.
    require(executor_->try_dispatch_batch(&task, 1) == 1);
    executor_->close();
  }
};
}
