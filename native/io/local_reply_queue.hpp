#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <vector>

namespace pal::shell::io {
// Passive byte-budgeted MPSC mailbox. Exactly one consumer, and destruction
// only after both that consumer and all publishers have joined. The byte
// budget includes reservations not yet linked; it excludes the active frame.
// No fixed frame-count limit or eager allocation proportional to the budget.
class LocalReplyQueue final {
public:
  using Frame = std::vector<std::uint8_t>;
  enum class PushResult { accepted, invalid, capacity, allocation_failed };

private:
  struct Node final {
    std::atomic<Node*> next{nullptr};
    Frame frame;
    explicit Node(Frame value) noexcept : frame(std::move(value)) {}
  };
  static_assert(std::atomic<Node*>::is_always_lock_free);
  static_assert(std::atomic<std::size_t>::is_always_lock_free);
  const std::size_t limit_;
  std::unique_ptr<Node> head_;
  std::atomic<Node*> tail_;
  std::atomic<std::size_t> queued_{0};

  bool reserve(std::size_t size) noexcept {
    auto before = queued_.load(std::memory_order_relaxed);
    do {
      if(size > limit_ - before) return false;
    } while(!queued_.compare_exchange_weak(before, before + size, std::memory_order_relaxed));
    return true;
  }

public:
  explicit LocalReplyQueue(std::size_t limit) : limit_(limit), head_(std::make_unique<Node>(Frame{})), tail_(head_.get()) {}
  LocalReplyQueue(std::nothrow_t, std::size_t limit) noexcept
      : limit_(limit), head_(new(std::nothrow) Node(Frame{})), tail_(head_.get()) {}
  [[nodiscard]] bool available() const noexcept { return bool(head_); }
  LocalReplyQueue(const LocalReplyQueue&) = delete;
  LocalReplyQueue& operator=(const LocalReplyQueue&) = delete;
  ~LocalReplyQueue() {
    // A publisher that exchanged the tail owes its predecessor link. Joined
    // publishers cannot leave a hidden suffix or outstanding byte reservation.
    while(!pop().empty()) {}
    if(queued_.load(std::memory_order_relaxed) != 0 || tail_.load(std::memory_order_relaxed) != head_.get()) std::terminate();
  }

private:
  friend struct LocalReplyQueueProbe;
  template <class AfterExchange> [[nodiscard]] PushResult push_after_exchange(Frame frame, AfterExchange after_exchange) noexcept {
    static_assert(noexcept(after_exchange()));
    const auto size = frame.size();
    if(!size || size > limit_) return PushResult::invalid;
    if(!reserve(size)) return PushResult::capacity;
    std::unique_ptr<Node> node(new(std::nothrow) Node(std::move(frame)));
    if(!node) {
      queued_.fetch_sub(size, std::memory_order_relaxed);
      return PushResult::allocation_failed;
    }
    // Exchange orders multiple publishers. The predecessor remains alive
    // until this publisher stores its successor: the consumer cannot move
    // past an unlinked predecessor. No publisher touches it after the store.
    auto* raw = node.release();
    auto* predecessor = tail_.exchange(raw, std::memory_order_acq_rel);
    after_exchange();
    predecessor->next.store(raw, std::memory_order_release);
    return PushResult::accepted;
  }

public:
  [[nodiscard]] PushResult push(Frame frame) noexcept {
    return push_after_exchange(std::move(frame), []() noexcept {});
  }

  // Empty is also the explicit temporary result for an unpublished head
  // link. The publisher must notify AFTER linking; never spin on the owner.
  [[nodiscard]] Frame pop() noexcept {
    if(!head_) return {};
    auto* next = head_->next.load(std::memory_order_acquire);
    if(!next) return {};
    auto frame = std::move(next->frame);
    head_.reset(next);
    if(queued_.fetch_sub(frame.size(), std::memory_order_relaxed) < frame.size()) std::terminate();
    return frame;
  }
  [[nodiscard]] std::size_t queued_bytes() const noexcept { return queued_.load(std::memory_order_relaxed); }
};
}
