#include "native/service/route_registry.hpp"
#include <cstdlib>
using Routes = pal::shell::service::RouteRegistry;
namespace domain = pal::shell::domain;
static Routes::Patch flags(std::initializer_list<std::pair<Routes::Flag, bool>> items) {
  Routes::Patch result;
  for(auto [name, value] : items) {
    result.present |= domain::route_bit(name);
    if(value) result.flags |= domain::route_bit(name);
  }
  return result;
}
static Routes::Observation snapshot(std::string epoch, Routes::Id session, std::string status, Routes::Id seq, Routes::Id out, std::string payload) {
  Routes::Observation r;
  r.epoch = std::move(epoch);
  r.output = "output";
  r.status = std::move(status);
  r.native = session;
  r.value = std::move(payload);
  r.order.sequence = pal::shell::contract::EventSequence{seq};
  r.order.bytes.stdout_bytes = pal::shell::contract::ByteCursor{out};
  r.order.terminal = Routes::terminal(r.status);
  return r;
}
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main() {
  Routes routes;
  Routes::Ticket initial;
  initial.target = 1;
  initial.operation = "operation";
  auto id = routes.create(initial);
  CHECK(id && routes.count() == 1);
  CHECK(routes.bind_operation("operation", id));
  auto sid = routes.allocate_public();
  CHECK(sid == (Routes::Id{1} << 48));
  CHECK(routes.bind_session(sid, id));
  routes.release(id);                         // indexes keep the record alive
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
  routes.cursor(1, "old", 3);
  routes.cursor(1, "new", 7);
  CHECK(routes.cursor(1, "old") == 3 && routes.cursor(2, "old") == 0);
  routes.clear_cursors();
  CHECK(routes.cursors().empty());
  Routes separate;
  CHECK(separate.workers().empty() && separate.allocate_public() == sid);
  {
    Routes owner;
    using F = Routes::Flag;
    Routes::Ticket t;
    t.target = 0;
    t.epoch = "worker-zero";
    t.operation = "command";
    t.origin = "turn";
    auto command = owner.create(t);
    CHECK(owner.bind_operation(t.operation, command));
    CHECK(owner.poll_connected(0, "worker-zero") == std::vector<std::string>{"turn"});
    CHECK(owner.poll_connected(0, "worker-zero").empty());
    owner.poll_offline(0, "worker-zero");
    CHECK(owner.poll_connected(0, "worker-zero") == std::vector<std::string>{"turn"});
    CHECK(owner.poll_connected(1, "worker-zero").empty());
    CHECK(owner.context_update(command, flags({{F::signed_grant, true}})) == 7);
    CHECK(owner.context_update(command, flags({{F::resolved, true}})) == 7);
    CHECK(owner.execution_records(0, false).empty());
    CHECK(owner.context_update(command, flags({{F::privileged, true}, {F::submitted, true}, {F::transient, true}})) == 0);
    CHECK(owner.get(command)->policy.phase.state() == domain::RouteOperation::State::Unsigned);
    auto restored = owner.execution_records(0, false);
    CHECK(restored.size() == 1 && restored[0].unsigned_grant && restored[0].hold && restored[0].kind == "privileged");
    CHECK(owner.context_update(command, flags({{F::signed_grant, true}})) == 0);
    CHECK(owner.get(command)->policy.phase.state() == domain::RouteOperation::State::Active);
    CHECK(owner.context_update(command, flags({{F::signed_grant, false}, {F::control, true}})) == 7);
    CHECK(!owner.get(command)->policy.has(F::control));
    auto running = owner.adopt(command, snapshot("worker-zero", 12, "running", 1, 2, "running payload"));
    CHECK(!running.code && running.session == (Routes::Id{1} << 48));
    CHECK(owner.context_update(command, flags({{F::resolved, false}})) == 7);
    auto terminal = owner.adopt(command, snapshot("worker-zero", 12, "exited", 2, 5, "terminal payload"));
    CHECK(!terminal.code && terminal.session == running.session);
    auto older = owner.adopt(command, snapshot("worker-zero", 12, "running", 1, 2, "stale payload"));
    CHECK(!older.code && older.value == "terminal payload");
    CHECK(owner.execution_records(0, false)[0].state == "delivery"); // transient output stays held.
    CHECK(owner.work({"turn"}) && owner.poll_groups({}).contains({0, "worker-zero"}));
    Routes::Ticket c;
    c.target = 0;
    c.epoch = "worker-zero";
    c.operation = "uncertain-control";
    c.origin = "turn";
    c.native = 12;
    c.output = "output";
    c.public_id = running.session;
    auto control = owner.create(c);
    CHECK(owner.bind_operation(c.operation, control));
    CHECK(owner.context_update(control, flags({{F::submitted, true}, {F::control, true}})) == 0);
    CHECK(owner.bind_session(c.public_id, control));
    CHECK(owner.event_owner(0, "worker-zero", "", 12).handle == command);
    CHECK(owner.event_owner(0, "worker-zero", "uncertain-control", 12).decision == 1);
    CHECK(owner.event_owner(0, "worker-zero", "foreign", 12).decision == 1);
    CHECK(owner.event_owner(1, "worker-zero", "command", 12).decision == 1);
    CHECK(owner.event_owner(0, "worker-zero", "", 99).decision == 2);
    CHECK(!owner.get(control)->policy.has(F::resolved));
    CHECK(owner.execution_records(0, false).back().state == "unknown");
    auto other_ticket = c;
    other_ticket.operation = "other-target";
    other_ticket.target = 1;
    other_ticket.public_id = 0;
    auto other_target = owner.create(other_ticket);
    CHECK(owner.bind_operation(other_ticket.operation, other_target));
    other_ticket.operation = "other-epoch";
    other_ticket.target = 0;
    other_ticket.epoch = "other-epoch";
    auto other_epoch = owner.create(other_ticket);
    CHECK(owner.bind_operation(other_ticket.operation, other_epoch));
    owner.retire_output(command);
    CHECK(!owner.lookup_operation("command") && owner.lookup_operation("uncertain-control") == control);
    CHECK(owner.consumed(c.public_id) && !owner.lookup_session(c.public_id) && !owner.context_present(command));
    CHECK(owner.adopt(control, snapshot("worker-zero", 12, "exited", 3, 5, "late control")).code == 4);
    CHECK(!owner.lookup_operation("uncertain-control") && !owner.lookup_session(c.public_id));
    CHECK(owner.adopt(command, snapshot("worker-zero", 12, "exited", 3, 5, "late command")).code == 4);
    CHECK(owner.adopt(command, snapshot("other-epoch", 12, "exited", 3, 5, "wrong epoch")).code == 3);
    CHECK(owner.context_update(command, flags({{F::submitted, true}})) == 7);
    CHECK(owner.lookup_operation("other-target") == other_target && owner.lookup_operation("other-epoch") == other_epoch);
    owner.release(owner.detach_operation("other-target"));
    owner.release(other_target);
    owner.release(owner.detach_operation("other-epoch"));
    owner.release(other_epoch);
    owner.release(command);
    owner.release(control);
    CHECK(owner.count() == 0 && !owner.work({}));
  }
}
