#pragma once
#include <atomic>
#include <cstdint>
#include <optional>

namespace pal::shell::domain {
// The end is exclusive. Exhaustion never advances or wraps the source,
// including when several callers race for its last remaining identity.
class BoundedIdSource final {
  std::atomic<std::uint64_t> next_;
  const std::uint64_t end_;

public:
  BoundedIdSource(std::uint64_t first, std::uint64_t end) noexcept : next_(first), end_(end) {}
  [[nodiscard]] std::optional<std::uint64_t> acquire() noexcept {
    auto candidate = next_.load(std::memory_order_relaxed);
    while(candidate && candidate < end_) {
      if(next_.compare_exchange_weak(candidate, candidate + 1, std::memory_order_relaxed)) return candidate;
    }
    return std::nullopt;
  }
};
}
