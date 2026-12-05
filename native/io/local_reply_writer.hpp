#pragma once
#include "native/domain/reply_writer.hpp"
#include <executor/uv_executor.h>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <deque>
#include <exception>
#include <latch>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <vector>

namespace pal::shell::io {
// Output-only writer for an existing private Unix socket. The caller retains
// fd ownership, and must join all other publishers before destroying this
// object. Only the writer lane accesses the poll handle and active frame.
class LocalReplyWriter final {
public:
  using Frame = std::vector<std::uint8_t>;

private:
  using Executor = flux_foundry::uv_executor;
  using Lifetime = domain::ReplyWriterLifetime;
  int fd_;
  const std::size_t limit_;
  Lifetime lifetime_;
  uv_loop_t loop_{};
  uv_poll_t poll_{};
  std::unique_ptr<Executor> executor_;
  std::latch ready_{1};
  std::exception_ptr init_exception_;
  int init_error_ = 0;
  std::thread writer_;
  std::atomic<bool> wake_pending_{false};
  // Short publishing critical section only; no OS IO or owner wait under it.
  // A later queue-only migration can replace this without changing IO.
  std::mutex pending_guard_;
  std::deque<Frame> pending_;
  std::size_t queued_ = 0;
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
      wake_pending_.store(false, std::memory_order_release);
      drain();
    });
    if(executor_->try_dispatch_batch(&task, 1) != 1) stop();
  }
  bool take_frame() noexcept {
    std::lock_guard lock(pending_guard_);
    if(pending_.empty()) return false;
    active_ = std::move(pending_.front());
    pending_.pop_front();
    queued_ -= active_.size();
    offset_ = 0;
    return true;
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
  void run() noexcept {
    init_error_ = uv_loop_init(&loop_);
    if(init_error_) {
      ready_.count_down();
      return;
    }
    try {
      // Object lifetime extends through every external publisher, even after
      // its libuv handle has closed on the owner lane.
      executor_ = std::make_unique<Executor>(std::nothrow, &loop_, 4);
      init_error_ = executor_->error();
      if(!init_error_) init_error_ = uv_poll_init_socket(&loop_, &poll_, fd_);
    } catch(...) { init_exception_ = std::current_exception(); }
    if(init_error_ || init_exception_) {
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

public:
  LocalReplyWriter(int fd, std::size_t limit) : fd_(fd), limit_(limit) {
    if(!limit_) throw std::invalid_argument("reply queue limit must be positive");
    writer_ = std::thread([this] { run(); });
    ready_.wait();
    if(init_error_ || init_exception_) {
      writer_.join();
      if(init_exception_) std::rethrow_exception(init_exception_);
      throw std::runtime_error(uv_strerror(init_error_));
    }
  }
  LocalReplyWriter(const LocalReplyWriter&) = delete;
  LocalReplyWriter& operator=(const LocalReplyWriter&) = delete;
  ~LocalReplyWriter() {
    stop();
    writer_.join();
    require(lifetime_.joined());
  }

  // Outcome is connection-level, exactly as the previous reply writer:
  // pressure/invalid frame means disconnect, never pretend delivery succeeded.
  void enqueue(Frame frame) {
    if(frame.empty() || frame.size() > limit_) {
      stop();
      return;
    }
    bool full = false;
    {
      std::lock_guard lock(pending_guard_);
      if(!lifetime_.open()) return;
      if(frame.size() > limit_ - queued_) full = true;
      else {
        const auto size = frame.size();
        pending_.push_back(std::move(frame));
        queued_ += size;
      }
    }
    if(full) stop();
    else notify();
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
