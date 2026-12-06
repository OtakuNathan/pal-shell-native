#pragma once

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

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

using SessionId = Number<struct SessionTag>;
using LocalOutputId = Number<struct LocalOutputTag>;
using WriteLeaseId = Number<struct WriteLeaseTag>;

// Opaque wire identities are not counters. Empty/malformed identities never
// become valid values, and no ordering relation is defined for them.
template <class Tag, std::size_t Limit> class Token final {
  std::string value_;
  explicit Token(std::string value) noexcept : value_(std::move(value)) {}

public:
  static std::optional<Token> parse(std::string value) noexcept {
    if(value.empty() || value.size() > Limit || value.find('\0') != std::string::npos) return std::nullopt;
    return Token(std::move(value));
  }
  [[nodiscard]] std::string value() const { return value_; }
  [[nodiscard]] bool operator==(const Token& other) const noexcept { return value_ == other.value_; }
};
using OperationId = Token<struct OperationTag, 128>;
using WorkerEpoch = Token<struct WorkerEpochTag, 64>;
using OutputToken = Token<struct OutputTag, 128>;
using BindingId = Token<struct BindingTag, 128>;
using TargetId = Number<struct TargetTag>; // zero identifies the existing local target
using PublicSessionId = Number<struct PublicSessionTag>;
using DeliveryRevision = Number<struct DeliveryRevisionTag>;
using ByteCursor = Number<struct ByteCursorTag>;
using Generation = Number<struct GenerationTag>;
using WatchGeneration = Number<struct WatchGenerationTag>;
using EventSequence = Number<struct EventSequenceTag>;
using WorkerEventCursor = Number<struct WorkerEventCursorTag>;
using MonotonicTime = Number<struct MonotonicTimeTag>;
using Duration = Number<struct DurationTag>;

} // namespace pal::shell::contract
