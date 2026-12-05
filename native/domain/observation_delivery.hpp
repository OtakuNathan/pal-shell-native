#pragma once
#include "native/contract/receipt.hpp"
#include <limits>
#define SM_DEF "native/domain/observation_delivery.inc"
#include "jacquard/machine.hpp"

namespace pal::shell::domain {
using contract::ByteCursor;
using contract::DeliveryRevision;
using contract::EventSequence;
using contract::Generation;
using contract::OutputCoverage;

// This state belongs to one *already bound* event. The enclosing owner
// checks worker epoch and session before admitting it. The generation
// identifies one claim attempt, not a session or an observation revision.
struct ObservationCapture {
  EventSequence event;
  DeliveryRevision revision;
  OutputCoverage bytes;
};
struct ObservationClaim {
  EventSequence event;
  DeliveryRevision revision;
  Generation generation;
};
enum class DeliveryCode : std::uint8_t { applied, refused, stale_claim, stale_preparation, generation_exhausted };

class ObservationDelivery final {
  struct Machine final : jacquard::ShellObservationDelivery::Machine<Machine> {
    struct Input {
      ObservationCapture capture{};
      ObservationClaim claim{};
    };
    template <Event> using payload_type = Input;
    ObservationCapture retained{};
    Generation claim_generation{};
    OutputCoverage delivered{};
    bool event_covered = false;
    bool acknowledged = false;
    explicit Machine(ObservationCapture value) noexcept : retained(value) {}
    [[nodiscard]] bool matches(ObservationClaim in) const noexcept {
      return in.event == retained.event && in.revision == retained.revision && in.generation == claim_generation && in.generation.present();
    }
    struct Rules {
      template <State F, Event E, State T> bool operator()(guard_t<F, E, T>, const Machine& self, Input in) const noexcept {
        if constexpr(E == Event::Prepare) {
          return in.capture.event == self.retained.event && in.capture.revision == self.retained.revision &&
                 in.capture.bytes.stdout_bytes == self.retained.bytes.stdout_bytes && in.capture.bytes.stderr_bytes == self.retained.bytes.stderr_bytes;
        } else if constexpr(E == Event::Claim) {
          return self.claim_generation.value() != std::numeric_limits<std::uint64_t>::max();
        } else if constexpr(E == Event::Abandon || E == Event::Commit || E == Event::Fail || E == Event::Acknowledge) {
          return self.matches(in.claim);
        } else return true;
      }
      template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Machine& self, Input) const noexcept {
        if constexpr(E == Event::Claim) self.claim_generation = Generation{self.claim_generation.value() + 1};
        if constexpr(E == Event::Commit || E == Event::Fail) self.event_covered = true;
        if constexpr(E == Event::Commit) self.delivered = self.retained.bytes;
        if constexpr(E == Event::Acknowledge) self.acknowledged = true;
        return true;
      }
    };
    using Hooks = jacquard::overload<Rules, jacquard::ignore_illegal>;
  };
  static_assert(Machine::validate_rulebook());
  Machine machine_;

public:
  using State = Machine::State;
  explicit ObservationDelivery(ObservationCapture capture) noexcept : machine_(capture) {}
  ObservationDelivery(const ObservationDelivery&) = delete;
  ObservationDelivery& operator=(const ObservationDelivery&) = delete;
  [[nodiscard]] DeliveryCode prepared(ObservationCapture value) noexcept {
    if(machine_.state() != State::Pending) return DeliveryCode::refused;
    return machine_.dispatch<Machine::Event::Prepare>(Machine::Input{.capture = value}) ? DeliveryCode::applied : DeliveryCode::stale_preparation;
  }
  [[nodiscard]] std::optional<ObservationClaim> claim() noexcept {
    if(!machine_.dispatch<Machine::Event::Claim>(Machine::Input{})) return std::nullopt;
    return ObservationClaim{machine_.retained.event, machine_.retained.revision, machine_.claim_generation};
  }
  [[nodiscard]] DeliveryCode abandon(ObservationClaim value) noexcept {
    if(!machine_.matches(value)) return DeliveryCode::stale_claim;
    return machine_.dispatch<Machine::Event::Abandon>(Machine::Input{.claim = value}) ? DeliveryCode::applied : DeliveryCode::refused;
  }
  [[nodiscard]] DeliveryCode committed(ObservationClaim value, bool delivered) noexcept {
    if(!machine_.matches(value)) return DeliveryCode::stale_claim;
    const bool applied = delivered ? machine_.dispatch<Machine::Event::Commit>(Machine::Input{.claim = value})
                                   : machine_.dispatch<Machine::Event::Fail>(Machine::Input{.claim = value});
    return applied ? DeliveryCode::applied : DeliveryCode::refused;
  }
  [[nodiscard]] DeliveryCode acknowledge(ObservationClaim value) noexcept {
    if(!machine_.matches(value)) return DeliveryCode::stale_claim;
    return machine_.dispatch<Machine::Event::Acknowledge>(Machine::Input{.claim = value}) ? DeliveryCode::applied : DeliveryCode::refused;
  }
  [[nodiscard]] bool retire() noexcept { return machine_.dispatch<Machine::Event::Retire>(Machine::Input{}); }
  [[nodiscard]] State state() const noexcept { return machine_.state(); }
  [[nodiscard]] bool event_covered() const noexcept { return machine_.event_covered; }
  [[nodiscard]] OutputCoverage delivered() const noexcept { return machine_.delivered; }
  [[nodiscard]] bool acknowledged() const noexcept { return machine_.acknowledged; }
};
} // namespace pal::shell::domain
