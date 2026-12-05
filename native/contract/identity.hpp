#pragma once

#include <compare>
#include <cstdint>

namespace pal::shell::contract {

template <class Tag> class Number final {
  std::uint64_t value_ = 0;

public:
  constexpr Number() noexcept = default;
  constexpr explicit Number(std::uint64_t value) noexcept : value_(value) {}
  [[nodiscard]] constexpr std::uint64_t value() const noexcept { return value_; }
  [[nodiscard]] constexpr bool present() const noexcept { return value_ != 0; }
  constexpr auto operator<=>(Number other) const noexcept { return value_ <=> other.value_; }
  constexpr bool operator==(Number other) const noexcept { return value_ == other.value_; }
};

using RequestId = Number<struct RequestTag>;
using OperationId = Number<struct OperationTag>;
using SessionId = Number<struct SessionTag>;
using OutputId = Number<struct OutputTag>;
using WorkerEpoch = Number<struct WorkerEpochTag>;
using Generation = Number<struct GenerationTag>;
using WatchGeneration = Number<struct WatchGenerationTag>;
using EventSequence = Number<struct EventSequenceTag>;
using MonotonicTime = Number<struct MonotonicTimeTag>;
using Duration = Number<struct DurationTag>;

} // namespace pal::shell::contract
