#pragma once
#include "native/contract/identity.hpp"
#include <algorithm>
#include <limits>

namespace pal::shell::domain {
using contract::ByteCursor;

// A byte allowance belongs to the current owner cursor, not to the
// requested bytes. It accounts only for owner-mediated capture (direct
// child file output remains measured by file metadata). A partial write
// commits only its physically retained
// prefix; a failed write cannot consume or fabricate the remaining bytes.
struct CaptureAllowance {
  ByteCursor before;
  std::uint64_t requested;
  std::uint64_t writable;
};

class OutputCaptureBudget final {
  const std::uint64_t limit_;
  ByteCursor retained_{};

public:
  constexpr explicit OutputCaptureBudget(std::uint64_t limit = 0) noexcept : limit_(limit) {}
  [[nodiscard]] constexpr bool limited() const noexcept { return limit_ != 0; }
  [[nodiscard]] constexpr ByteCursor retained() const noexcept { return retained_; }
  [[nodiscard]] constexpr CaptureAllowance plan(std::uint64_t count) const noexcept {
    const auto ceiling = limited() ? limit_ : std::numeric_limits<std::uint64_t>::max();
    return {retained_, count, std::min(count, ceiling - retained_.value())};
  }
  [[nodiscard]] constexpr bool commit(CaptureAllowance allowance, std::uint64_t written) noexcept {
    const auto expected = plan(allowance.requested);
    if(allowance.before != expected.before || allowance.writable != expected.writable || written > expected.writable) return false;
    retained_ = ByteCursor{retained_.value() + written};
    return true;
  }
};
}
