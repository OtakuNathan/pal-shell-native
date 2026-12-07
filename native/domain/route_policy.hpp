#pragma once
#include "native/domain/observation_snapshot.hpp"
#define SM_DEF "native/domain/route_operation.inc"
#include "jacquard/machine.hpp"
namespace pal::shell::domain {
struct RouteOperation final : jacquard::ShellRouteOperation::Machine<RouteOperation> {
  struct Rules {
    template <State F, Event E, State T> constexpr bool operator()(trans_t<F, E, T>, RouteOperation&) const noexcept { return true; }
  };
  using Hooks = jacquard::overload<Rules, jacquard::allow_all, jacquard::ignore_illegal>;
};
static_assert(RouteOperation::validate_rulebook());
enum class RouteFlag : unsigned { submitted, privileged, signed_grant, resolved, read_only, control, transient, count };
inline constexpr std::array route_flag_names{"submitted", "privileged", "signed", "resolved", "read_only", "control", "transient"};
constexpr unsigned route_bit(RouteFlag f) noexcept { return 1U << static_cast<unsigned>(f); }
struct RoutePatch {
  unsigned present = 0, flags = 0;
  bool status_present = false;
  std::optional<std::string> status;
};
struct RoutePolicy : RoutePatch {
  RouteOperation phase;
  bool has(RouteFlag f) const noexcept { return flags & route_bit(f); }
  bool update(RoutePatch patch) noexcept {
    if((patch.present | patch.flags) >> static_cast<unsigned>(RouteFlag::count)) return false;
    if(phase.state() == RouteOperation::State::Retired) return false;
    const auto next = (flags & ~patch.present) | (patch.flags & patch.present);
    constexpr auto monotone = route_bit(RouteFlag::submitted) | route_bit(RouteFlag::signed_grant) | route_bit(RouteFlag::resolved);
    if((flags & monotone & ~next) != 0) return false;
    constexpr auto identity =
        route_bit(RouteFlag::privileged) | route_bit(RouteFlag::control) | route_bit(RouteFlag::read_only) | route_bit(RouteFlag::transient);
    if(has(RouteFlag::submitted) && ((next ^ flags) & identity)) return false;
    if((next & route_bit(RouteFlag::signed_grant)) && !(next & route_bit(RouteFlag::submitted))) return false;
    auto candidate = phase;
    using S = RouteOperation::State;
    using E = RouteOperation::Event;
    const auto desired = (next & route_bit(RouteFlag::resolved))     ? S::Resolved
                         : !(next & route_bit(RouteFlag::submitted)) ? S::Planning
                         : (next & route_bit(RouteFlag::privileged)) && !(next & (route_bit(RouteFlag::signed_grant) | route_bit(RouteFlag::control)))
                             ? S::Unsigned
                             : S::Active;
    if(candidate.state() != desired) {
      const auto event = desired == S::Resolved ? E::Resolve : desired == S::Unsigned ? E::Prepare : candidate.state() == S::Unsigned ? E::Sign : E::Submit;
      if(!candidate.dispatch(event) || candidate.state() != desired) return false;
    }
    phase = candidate;
    present |= patch.present;
    flags = next;
    if(patch.status_present) {
      status_present = true;
      status = std::move(patch.status);
    }
    return true;
  }
  void retire() noexcept { (void)phase.dispatch<RouteOperation::Event::Retire>(); }
};
}
