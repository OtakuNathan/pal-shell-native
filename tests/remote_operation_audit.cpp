// Pure finite conformance driver. No transport, authorization or execution.
#include <array>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <vector>
#define SM_DEF "tests/remote_audit_topology.inc"
#include "jacquard/machine.hpp"

struct Audit final : jacquard::ShellRemoteAudit::Machine<Audit> {
  unsigned bit = 0;
  explicit Audit(unsigned value) noexcept : bit(value) {}
  struct Rules {
    template <State F, Event E, State T> bool operator()(guard_t<F, E, T>, const Audit& self) const noexcept {
#define BEGIN_MACHINE(Name)
#define STATE(S)
#define EVENT(Ev)
#define INIT(S)
#define TERMINAL(S)
#define END_MACHINE
#define SHELL_AUDIT_EDGE(From, Ev, To, mask)                                                                                                                   \
  if constexpr(F == State::From && E == Event::Ev && T == State::To) return (mask & self.bit) != 0;
#include "tests/remote_audit_edges.inc"
#undef SHELL_AUDIT_EDGE
#undef BEGIN_MACHINE
#undef STATE
#undef EVENT
#undef INIT
#undef TERMINAL
#undef END_MACHINE
      return false;
    }
    template <State F, Event E, State T> bool operator()(trans_t<F, E, T>, Audit&) const noexcept { return true; }
  };
  using Hooks = jacquard::overload<Rules, jacquard::ignore_illegal>;
};
static_assert(Audit::validate_rulebook());
using Topology = jacquard::ShellRemoteAudit;
int main() {
  constexpr std::array kinds{"control", "execution", "privileged", "shutdown"};
  for(unsigned k = 0; k < kinds.size(); ++k)
    for(unsigned hold = 0; hold < 2; ++hold) {
      std::array<std::optional<Audit>, Topology::NS> reached;
      std::vector<Audit> queue;
      queue.emplace_back(1u << (k * 2 + hold));
      reached[Topology::ix(queue.front().state())] = queue.front();
      for(std::size_t i = 0; i < queue.size(); ++i) {
        auto seed = queue[i];
        for(std::size_t e = 0; e < Topology::NE; ++e) {
          auto next = seed;
          next.dispatch(static_cast<Audit::Event>(e));
          auto index = Topology::ix(next.state());
          if(!reached[index]) {
            reached[index] = next;
            queue.push_back(next);
          }
        }
      }
      for(auto seed : queue)
        for(std::size_t e = 0; e < Topology::NE; ++e) {
          auto next = seed;
          auto event = static_cast<Audit::Event>(e);
          next.dispatch(event);
          std::printf("%s %u %s %s %s\n", kinds[k], hold, Topology::state_name(seed.state()), Topology::event_name(event), Topology::state_name(next.state()));
        }
    }
}
