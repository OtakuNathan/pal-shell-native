#include "native/service/hub_registry.hpp"
#include <cassert>

int main() {
  using namespace pal::shell::service::hub_registry;

  Service hub;
  assert(hub.add_target({1, "alpha", "a1", "w1", "bind-1", true}) == 0);
  assert(hub.add_target({1, "dup", "", "w1", "bind-x", true}) == 3);
  assert(hub.add_target({2, "beta", "a1", "w2", "bind-2", false}) == 4);
  assert(hub.add_target({2, "beta", "b2", "w2", "bind-2", false}) == 0);
  assert(hub.add_target({3, "beta", "c3", "w3", "bind-3", false}) == 0);
  assert(hub.set_local_privilege_target(2) == 3);
  assert(hub.set_local_privilege_target(1) == 0);
  assert(hub.freeze());
  assert(hub.add_target({4, "late", "", "w4", "bind-4", false}) == 1);

  auto r1 = hub.resolve_id(1);
  assert(r1.ok && r1.target == 1 && r1.binding == "bind-1");
  auto r_short = hub.resolve_alias("a1");
  assert(r_short.ok && r_short.target == 1);
  auto r_num = hub.resolve_alias("1");
  assert(!r_num.ok && r_num.error_code == "invalid_target");
  assert(r_num.error_message.find("Pass the JSON integer 1 or exact name \"alpha\"") != std::string::npos);
  auto r_amb = hub.resolve_alias("beta");
  assert(!r_amb.ok && r_amb.error_code == "ambiguous_target");
  auto r_priv = hub.resolve_local_privilege();
  assert(r_priv.ok && r_priv.target == 1);
  assert(hub.verify_binding(1, "bind-1"));
  assert(!hub.verify_binding(1, "wrong"));

  assert(hub.begin_dispatch());
  assert(hub.active() == 1);
  assert(hub.begin_close());
  assert(!hub.closed());
  assert(!hub.finish_close());
  assert(hub.end_dispatch());
  assert(hub.active() == 0);
  assert(hub.finish_close());
  assert(hub.closed());
  return 0;
}
