#pragma once
#include "native/service/route_registry.hpp"
#include <lease/lease.hpp>
#include <thread>
#include <stdexcept>
namespace portal::pal_shell {
using RouteOwner = ::pal::shell::service::RouteRegistry;
using RouteId = RouteOwner::Id;
using RoutePatch = RouteOwner::Patch;
using RouteObservation = RouteOwner::Observation;
using RouteAdoption = RouteOwner::Adoption;
using RouteEventOwner = RouteOwner::EventOwner;
struct RouteIndex {
  bool sessions;
  std::vector<std::pair<std::string, RouteId>> entries;
};
struct EpochView {
  std::map<RouteId, RouteOwner::Frontier> workers;
  std::map<RouteId, std::set<std::string, std::less<>>> retired;
};
struct CursorView {
  std::map<std::pair<RouteId, std::string>, RouteId> entries;
};
struct RouteContext {
  RoutePatch policy;
  RouteId target;
  std::string origin;
};
struct RouteTurns {
  std::vector<std::string> values;
};
struct RouteGroups {
  std::set<RouteOwner::Group> values;
};
struct RouteExecutions {
  std::vector<RouteOwner::ExecutionRecord> values;
};
class RouteRegistry final {
  RouteOwner root_;
  lease::access::exclusive_access<RouteOwner> owner_{lease::access::make_rw(root_)};
  const std::thread::id thread_ = std::this_thread::get_id();
  void check() const {
    if(std::this_thread::get_id() != thread_) throw std::runtime_error("route registry accessed outside its owner thread");
  }
  template <class F> auto read(F fn) const {
    check();
    return owner_.borrow_ro().read(std::move(fn));
  }
  template <class F> auto write(F fn) {
    check();
    return owner_.write(std::move(fn));
  }
  template <class Core> static auto& record(Core& core, RouteId id) {
    auto* value = core.get(id);
    if(!value) throw std::invalid_argument("retired route handle");
    return *value;
  }
  static RouteIndex index_value(lease::access::shared_access<RouteOwner> owner, bool sessions, bool contexts = false) {
    return owner.read([=](RouteOwner const& core) {
      struct Item {
        RouteId order;
        std::string key;
        RouteId handle;
      };
      std::vector<Item> ordered;
      if(sessions)
        for(auto const& [key, value] : core.sessions()) ordered.push_back({value.order, std::to_string(key), value.handle});
      else
        for(auto const& [key, value] : core.operations())
          if(!contexts || core.context_present(value.handle)) ordered.push_back({value.order, key, value.handle});
      std::sort(ordered.begin(), ordered.end(), [](auto const& a, auto const& b) { return a.order < b.order; });
      RouteIndex result{sessions, {}};
      for(auto& item : ordered) result.entries.emplace_back(std::move(item.key), item.handle);
      return result;
    });
  }

public:
  explicit RouteRegistry(bool) {}
  RouteId create(RouteId target, std::string epoch, std::string operation, std::string origin, std::string kind) {
    return write([&](RouteOwner& core) {
      RouteOwner::Ticket value;
      value.target = target;
      value.epoch = std::move(epoch);
      value.operation = std::move(operation);
      value.origin = std::move(origin);
      value.kind = std::move(kind);
      const auto id = core.create(std::move(value));
      if(!id) throw std::runtime_error("route handles exhausted");
      return id;
    });
  }
  void retain(RouteId id) {
    write([=](RouteOwner& core) {
      if(!core.retain(id)) throw std::invalid_argument("invalid route handle");
    });
  }
  void release(RouteId id) {
    write([=](RouteOwner& core) { core.release(id); });
  }
  RouteId count() const {
    return read([](RouteOwner const& core) { return core.count(); });
  }
  std::string read_text(RouteId id, std::string field) const {
    return read([&](RouteOwner const& core) -> std::string {
      auto const& r = record(core, id);
      if(field == "epoch") return r.epoch;
      if(field == "operation_id") return r.operation;
      if(field == "origin_turn") return r.origin;
      if(field == "output_id") return r.output;
      if(field == "kind") return r.kind;
      if(field == "binding") return r.binding;
      if(field == "target_name") return r.name;
      if(field == "latest_result") return r.observed ? r.observed->value : r.latest;
      throw std::invalid_argument("unknown route text field");
    });
  }
  void write_text(RouteId id, std::string field, std::string value) {
    write([&](RouteOwner& core) {
      auto& r = record(core, id);
      if(r.observed && (field == "epoch" || field == "output_id" || field == "latest_result"))
        throw std::invalid_argument("published route observations require typed adoption");
      if(field == "epoch") r.epoch = std::move(value);
      else if(field == "output_id") r.output = std::move(value);
      else if(field == "binding") r.binding = std::move(value);
      else if(field == "target_name") r.name = std::move(value);
      else if(field == "latest_result") {
        r.latest = std::move(value);
        r.observed.reset();
      } else throw std::invalid_argument("immutable or unknown route text field");
    });
  }
  RouteId read_number(RouteId id, std::string field) const {
    return read([&](RouteOwner const& core) {
      auto const& r = record(core, id);
      if(field == "target") return r.target;
      if(field == "native_id") return r.native;
      if(field == "public_id") return r.public_id;
      throw std::invalid_argument("unknown route numeric field");
    });
  }
  void write_number(RouteId id, std::string field, RouteId value) {
    write([&](RouteOwner& core) {
      auto& r = record(core, id);
      if(r.observed) throw std::invalid_argument("published route identity requires typed adoption");
      if(field == "native_id") r.native = value;
      else if(field == "public_id") r.public_id = value;
      else throw std::invalid_argument("immutable or unknown route numeric field");
    });
  }
  RouteId lookup(bool sessions, RouteId session, std::string operation) const {
    return read([&](RouteOwner const& core) { return sessions ? core.lookup_session(session) : core.lookup_operation(operation); });
  }
  void bind(bool sessions, RouteId session, std::string operation, RouteId id) {
    write([&](RouteOwner& core) {
      if(!(sessions ? core.bind_session(session, id) : core.bind_operation(std::move(operation), id)))
        throw std::invalid_argument("invalid route index handle");
    });
  }
  RouteId detach(bool sessions, RouteId session, std::string operation) {
    return write([&](RouteOwner& core) { return sessions ? core.detach_session(session) : core.detach_operation(operation); });
  }
  RouteId index_count(bool sessions) const {
    return read([=](RouteOwner const& core) { return sessions ? core.sessions().size() : core.operations().size(); });
  }
  bool same_epoch(RouteId id, std::string epoch) const {
    return read([&](RouteOwner const& core) { return core.same_epoch(id, epoch); });
  }
  RouteIndex index(bool sessions) const {
    check();
    return index_value(owner_.borrow_ro(), sessions);
  }
  RouteIndex context_index() const {
    check();
    return index_value(owner_.borrow_ro(), false, true);
  }
  RouteId allocate(bool public_id) {
    return write([=](RouteOwner& core) {
      const auto id = public_id ? core.allocate_public() : core.allocate_rpc();
      if(!id) throw std::runtime_error("route identity exhausted");
      return id;
    });
  }
  void observe_epoch(RouteId target, std::string epoch, RouteId sequence) {
    write([&](RouteOwner& core) { core.observe_epoch(target, std::move(epoch), sequence); });
  }
  void reject_epoch(RouteId target, std::string epoch, RouteId sequence) {
    write([&](RouteOwner& core) { core.reject_epoch(target, epoch, sequence); });
  }
  EpochView epochs() const {
    return read([](RouteOwner const& core) { return EpochView{core.workers(), core.retired()}; });
  }
  RouteId cursor(RouteId target, std::string epoch) const {
    return read([&](RouteOwner const& core) { return core.cursor(target, epoch); });
  }
  void set_cursor(RouteId target, std::string epoch, RouteId value) {
    write([&](RouteOwner& core) { core.cursor(target, std::move(epoch), value); });
  }
  CursorView cursors() const {
    return read([](RouteOwner const& core) { return CursorView{core.cursors()}; });
  }
  void clear_cursors() {
    write([](RouteOwner& core) { core.clear_cursors(); });
  }
  int context_update(RouteId id, RoutePatch patch) {
    return write([&](RouteOwner& core) { return core.context_update(id, std::move(patch)); });
  }
  bool context_present(RouteId id) const {
    return read([=](RouteOwner const& core) { return core.context_present(id); });
  }
  void context_erase(RouteId id) {
    write([=](RouteOwner& core) { core.context_erase(id); });
  }
  RouteContext context_values(RouteId id) const {
    return read([=](RouteOwner const& core) {
      auto const& r = record(core, id);
      if(!r.context) throw std::invalid_argument("retired route context");
      return RouteContext{r.policy, r.target, r.origin};
    });
  }
  RouteAdoption adopt(RouteId id, RouteObservation input, std::string value) {
    return write([&](RouteOwner& core) {
      input.value = std::move(value);
      return core.adopt(id, std::move(input));
    });
  }
  RouteExecutions execution_records(RouteId target, bool delivery) const {
    return read([=](RouteOwner const& core) { return RouteExecutions{core.execution_records(target, delivery)}; });
  }
  RouteGroups poll_groups(RouteTurns turns) const {
    return read([&](RouteOwner const& core) { return RouteGroups{core.poll_groups(turns.values)}; });
  }
  void poll_offline(RouteId target, std::string epoch) {
    write([&](RouteOwner& core) { core.poll_offline(target, epoch); });
  }
  RouteTurns poll_connected(RouteId target, std::string epoch) {
    return write([&](RouteOwner& core) { return RouteTurns{core.poll_connected(target, std::move(epoch))}; });
  }
  bool work(RouteTurns turns) const {
    return read([&](RouteOwner const& core) { return core.work(turns.values); });
  }
  RouteEventOwner event_owner(RouteId target, std::string epoch, std::string execution, RouteId session) const {
    return read([&](RouteOwner const& core) { return core.event_owner(target, epoch, execution, session); });
  }
  bool consumed(RouteId session) const {
    return read([=](RouteOwner const& core) { return core.consumed(session); });
  }
  void consume(RouteId session) {
    write([=](RouteOwner& core) { core.consume(session); });
  }
  void retire_output(RouteId id) {
    write([=](RouteOwner& core) { core.retire_output(id); });
  }
};
}
