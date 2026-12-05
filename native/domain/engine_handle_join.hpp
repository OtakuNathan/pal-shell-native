#pragma once
#ifdef PAL_SHELL_GENERATED_CLOCK
#include "native/domain/physical_join.hpp"
namespace portal::pal_shell {
using EngineHandleJoin = ::pal::shell::domain::PhysicalJoin;
}
#else
#include <cstdint>
#include <limits>
namespace portal::pal_shell {
// Explicit old-build compatibility implementation, never selected at runtime.
class EngineHandleJoin final {
  std::uint32_t pins_ = 0;
  bool retired_ = false;

public:
  [[nodiscard]] bool pin() noexcept {
    if(retired_ || pins_ == std::numeric_limits<std::uint32_t>::max()) return false;
    ++pins_;
    return true;
  }
  [[nodiscard]] bool unpin() noexcept {
    if(!pins_) return false;
    --pins_;
    return true;
  }
  [[nodiscard]] bool retire() noexcept {
    if(retired_) return false;
    retired_ = true;
    return true;
  }
  [[nodiscard]] bool joined() const noexcept { return retired_ && !pins_; }
};
}
#endif
