#pragma once
#include <atomic>
#include <cstdint>
#include <limits>
#define SM_DEF "native/domain/engine_ingress.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
// A local publication-lifetime gate, not an operation admission/authorization
// policy. An accepted publisher must finish handing off its existing task
// before the owner may enqueue shutdown. The count excludes queued/active
// work; those obligations remain with FF and the physical join ledger.
//
// This Jacquard pin predates its atomic runtime. Reduce the generated
// deterministic relation plus its count guard in a single CAS domain.
class EngineIngress final {
  using Spec = jacquard::ShellEngineIngress;
  using Word = std::uint32_t;
  static constexpr unsigned state_bits = 8;
  static constexpr Word state_mask = (Word{1} << state_bits) - 1;
  static constexpr Word max_publishers = std::numeric_limits<Word>::max() >> state_bits;

public:
  using State = Spec::State;
  using Event = Spec::Event;
  enum class PostResult { accepted, unbound, closed, capacity };

private:
  static_assert(std::atomic<Word>::is_always_lock_free);
  static_assert(Spec::NS <= state_mask && Spec::kMaxFanout == 1);

  static constexpr Word pack(State state, Word count) noexcept { return (count << state_bits) | static_cast<Word>(state); }
  static constexpr State mode(Word word) noexcept { return static_cast<State>(word & state_mask); }
  static constexpr Word publishers(Word word) noexcept { return word >> state_bits; }
  std::atomic<Word> word_{pack(Spec::kInitial, 0)};

  template <Event E> static constexpr State target(State from) noexcept {
    for(auto edge : Spec::Tab::kEdges) {
      if(edge.from == from && edge.event == E) return edge.to;
    }
    return State::COUNT;
  }

  struct Change {
    bool accepted;
    State from;
  };

  template <Event E> Change advance() noexcept {
    Word before = word_.load(std::memory_order_acquire);
    for(;;) {
      const auto from = mode(before);
      const auto to = target<E>(from);
      auto count = publishers(before);
      if(to == State::COUNT) return {false, from};
      if constexpr(E == Event::Post) {
        if(count == max_publishers) return {false, from};
        ++count;
      }
      if constexpr(E == Event::Published) {
        if(count == 0) return {false, from};
        --count;
      }
      if constexpr(E == Event::Drain) {
        if(count != 0) return {false, from};
      }
      if(word_.compare_exchange_weak(before, pack(to, count), std::memory_order_acq_rel, std::memory_order_acquire)) {
        if constexpr(E == Event::BindReady || E == Event::BindEmpty || E == Event::Published) {
          if(to == State::Closing && count == 0) word_.notify_all();
        }
        return {true, from};
      }
    }
  }

public:
  [[nodiscard]] bool begin_bind() noexcept { return advance<Event::BeginBind>().accepted; }
  [[nodiscard]] bool finish_bind(bool ready) noexcept { return ready ? advance<Event::BindReady>().accepted : advance<Event::BindEmpty>().accepted; }
  [[nodiscard]] PostResult acquire_post() noexcept {
    auto change = advance<Event::Post>();
    if(change.accepted) return PostResult::accepted;
    if(change.from == State::Unbound || change.from == State::Binding) return PostResult::unbound;
    if(change.from == State::Open) return PostResult::capacity;
    return PostResult::closed;
  }
  [[nodiscard]] bool published() noexcept { return advance<Event::Published>().accepted; }
  [[nodiscard]] bool close() noexcept { return advance<Event::Close>().accepted; }

  // Only the synchronous host close winner uses this blocking boundary.
  // The reactor does not wait for publishers and producers never wait here.
  [[nodiscard]] bool wait_and_drain() noexcept {
    for(;;) {
      auto before = word_.load(std::memory_order_acquire);
      if(mode(before) == State::Closing && publishers(before) == 0) return advance<Event::Drain>().accepted;
      if(mode(before) != State::Closing && mode(before) != State::ClosingBind) return false;
      word_.wait(before, std::memory_order_acquire);
    }
  }
  [[nodiscard]] bool joined() noexcept { return advance<Event::Join>().accepted; }
  [[nodiscard]] State state() const noexcept { return mode(word_.load(std::memory_order_acquire)); }
  [[nodiscard]] Word outstanding() const noexcept { return publishers(word_.load(std::memory_order_acquire)); }
};
}
