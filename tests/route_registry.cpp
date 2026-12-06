#include "native/service/route_registry.hpp"
#include <cstdlib>
using Routes = pal::shell::service::RouteRegistry;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
int main() {
  Routes routes;
  Routes::Ticket initial;
  initial.target = 1; initial.operation = "operation";
  auto id = routes.create(initial);
  CHECK(id && routes.count() == 1);
  CHECK(routes.bind_operation("operation", id));
  auto sid = routes.allocate_public();
  CHECK(sid == (Routes::Id{1} << 48));
  CHECK(routes.bind_session(sid, id));
  routes.release(id); // indexes keep the record alive
  CHECK(routes.get(id) && routes.retain(id)); // in-flight reply handle
  routes.release(routes.detach_operation("operation"));
  routes.release(routes.detach_session(sid));
  CHECK(routes.get(id) && routes.count() == 1);
  routes.release(id);
  CHECK(!routes.get(id) && !routes.retain(id) && routes.count() == 0);
  auto replacement = routes.create(initial);
  CHECK(replacement > id && !routes.bind_operation("old", id));
  CHECK(routes.bind_operation("operation", replacement));
  CHECK(routes.bind_operation("operation", replacement)); // same binding retains once
  CHECK(routes.detach_operation("missing") == 0);
  routes.release(routes.detach_operation("operation"));
  routes.release(replacement);
  CHECK(routes.count() == 0);
  routes.observe_epoch(1, "old", 5);
  routes.observe_epoch(1, "stale", 4);
  CHECK(routes.workers().at(1).epoch == "old");
  routes.observe_epoch(1, "new", 6);
  routes.observe_epoch(1, "old", 7);
  CHECK(routes.workers().at(1).epoch == "new");
  routes.reject_epoch(1, "old", 8);
  CHECK(routes.workers().at(1).epoch == "new");
  routes.reject_epoch(1, "new", 8);
  CHECK(!routes.workers().at(1).epoch);
  routes.observe_epoch(1, "new", 9);
  CHECK(!routes.workers().at(1).epoch);
  routes.observe_epoch(1, "next", 7);
  CHECK(routes.workers().at(1).epoch == "next" && routes.workers().at(1).sequence == 8);
  routes.cursor(1, "old", 3); routes.cursor(1, "new", 7);
  CHECK(routes.cursor(1, "old") == 3 && routes.cursor(2, "old") == 0);
  routes.clear_cursors();
  CHECK(routes.cursors().empty());
  Routes separate;
  CHECK(separate.workers().empty() && separate.allocate_public() == sid);
}
