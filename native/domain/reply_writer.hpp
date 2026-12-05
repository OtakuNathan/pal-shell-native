#pragma once
#include <atomic>
#define SM_DEF "native/domain/reply_writer.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// The transport owner's lifetime only. Wire and operation authority are
// deliberately outside this machine.
class ReplyWriterLifetime final {
  using Spec = jacquard::ShellReplyWriter;

public:
  using State = Spec::State;

private:
  using Event = Spec::Event;
  static_assert(Spec::kMaxFanout == 1);
  static_assert(std::atomic<State>::is_always_lock_free);
  std::atomic<State> state_{Spec::kInitial};
  template <Event E> bool advance() noexcept {
    auto before = state_.load(std::memory_order_acquire);
    for(auto edge : Spec::Tab::kEdges) {
      if(edge.from == before && edge.event == E) return state_.compare_exchange_strong(before, edge.to, std::memory_order_acq_rel, std::memory_order_acquire);
    }
    return false;
  }

public:
  [[nodiscard]] bool stop() noexcept { return advance<Event::Stop>(); }
  [[nodiscard]] bool handle_closed() noexcept { return advance<Event::HandleClose>(); }
  [[nodiscard]] bool joined() noexcept { return advance<Event::Join>(); }
  [[nodiscard]] bool open() const noexcept { return state_.load(std::memory_order_acquire) == State::Open; }
  [[nodiscard]] State state() const noexcept { return state_.load(std::memory_order_acquire); }
};
}
