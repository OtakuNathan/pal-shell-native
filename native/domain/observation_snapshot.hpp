#pragma once
#include "native/domain/observation_facts.hpp"
#include <variant>
#define SM_DEF "native/domain/observation_capture.inc"
#include "jacquard/machine.hpp"
namespace pal::shell::domain {
struct ObservationCapturePhase final : jacquard::ShellObservationCapture::Machine<ObservationCapturePhase> {
  struct Rules {
    template <State F, Event E, State T> constexpr bool operator()(trans_t<F, E, T>, ObservationCapturePhase&) const noexcept { return true; }
  };
  using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
};
static_assert(ObservationCapturePhase::validate_rulebook());
// Missing, explicit null, integer and text stay distinct. Booleans normalize
// to 0/1 at the ABI to preserve Python's existing scalar equality semantics.
struct ObservationScalar {
  using Value = std::variant<std::monostate, std::nullptr_t, std::int64_t, std::uint64_t, std::string>;
  Value value;
  using Numeric = std::pair<bool, std::uint64_t>;
  std::optional<Numeric> number() const noexcept {
    if(auto* n = std::get_if<std::uint64_t>(&value)) return Numeric{false, *n};
    if(auto* n = std::get_if<std::int64_t>(&value)) {
      if(*n < 0) return Numeric{true, static_cast<std::uint64_t>(-(*n + 1)) + 1};
      return Numeric{false, static_cast<std::uint64_t>(*n)};
    }
    return {};
  }
  bool truth() const noexcept {
    if(auto n = number()) return n->second != 0;
    if(auto* text = std::get_if<std::string>(&value)) return !text->empty();
    return false;
  }
  bool operator==(ObservationScalar const& other) const noexcept {
    auto a = number(), b = other.number();
    return a && b ? a == b : value == other.value;
  }
};
enum class ObservationField : std::size_t { session, target, status, returncode, signal, error, watching, deadline, wake, truncated, observation_error, count };
inline constexpr std::array observation_field_names{"session_id", "target",       "status",   "returncode", "signal",           "error",
                                                    "watching",   "has_deadline", "has_wake", "truncated",  "observation_error"};
using ObservationFields = std::array<ObservationScalar, static_cast<std::size_t>(ObservationField::count)>;
struct ObservationOrder {
  contract::WatchGeneration watch;
  contract::EventSequence sequence;
  contract::OutputCoverage bytes;
  bool terminal = false;
};
inline bool snapshot_is_older(ObservationOrder after, ObservationOrder before) noexcept {
  return contract::is_regression({after.watch < before.watch, after.sequence < before.sequence, before.terminal && !after.terminal,
                                  after.bytes.stdout_bytes < before.bytes.stdout_bytes || after.bytes.stderr_bytes < before.bytes.stderr_bytes});
}
struct ObservationProjection {
  ObservationFields fields;
  SemanticClock deadline, wake;
  bool operator==(ObservationProjection const&) const noexcept = default;
};
struct ObservationSnapshotInput {
  ObservationFields fields;
  ObservationOrder order;
  contract::Duration elapsed, remaining, wake_remaining;
};
struct ObservationProjected {
  ObservationProjection projection;
  ObservationOrder order;
};
inline std::optional<ObservationProjected> observation_projection(ObservationSnapshotInput input) noexcept {
  auto* status = std::get_if<std::string>(&input.fields[static_cast<std::size_t>(ObservationField::status)].value);
  if(!status) return {};
  auto process = contract::parse_process_status(*status);
  input.order.terminal = process && contract::terminal(*process);
  auto deadline =
      semantic_clock({input.fields[static_cast<std::size_t>(ObservationField::deadline)].truth(), !input.order.terminal, input.elapsed, input.remaining});
  auto wake = semantic_clock({input.fields[static_cast<std::size_t>(ObservationField::wake)].truth(), true, input.elapsed, input.wake_remaining});
  if(!deadline || !wake) return {};
  return ObservationProjected{ObservationProjection{std::move(input.fields), *deadline, *wake}, input.order};
}
}
