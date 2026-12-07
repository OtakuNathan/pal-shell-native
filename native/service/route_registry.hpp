#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "native/domain/route_policy.hpp"

namespace pal::shell::service {
// Resident owner lane only. Handles and both indexes hold explicit references;
// removing an index cannot destroy a ticket retained by an in-flight reply.
class RouteRegistry final {
public:
  using Id = std::uint64_t;
  using Patch = domain::RoutePatch;
  using Flag = domain::RouteFlag;
  struct Observation {
    std::string epoch, output, status, value;
    Id native = 0;
    domain::ObservationOrder order;
  };
  struct Ticket {
    Id target = 0, native = 0, public_id = 0;
    std::string epoch, operation, origin, output, kind = "execution", binding, name, latest = "null";
    domain::RoutePolicy policy;
    bool context = false;
    std::optional<Observation> observed;
  };
  struct Adoption {
    int code = 0;
    Id session = 0;
    std::string value;
  };
  struct EventOwner {
    unsigned decision = 0;
    Id handle = 0;
  }; // 0 adopt, 1 skip, 2 defer.
  struct ExecutionRecord {
    std::string operation, epoch, state, output, kind;
    Id session = 0;
    bool hold = false, control = false, privileged = false, unsigned_grant = false;
  };
  struct Index {
    Id handle, order;
  };
  struct Frontier {
    Id sequence;
    std::optional<std::string> epoch;
  };

private:
  struct Entry {
    Ticket ticket;
    Id references = 1;
  };
  std::map<Id, Entry> records_;
  std::map<std::string, Index, std::less<>> operations_;
  std::map<Id, Index> sessions_;
  std::map<Id, Frontier> workers_;
  std::map<Id, std::set<std::string, std::less<>>> retired_;
  std::map<std::pair<Id, std::string>, Id> cursors_;
  std::set<Id> consumed_;
  std::set<std::pair<Id, std::string>> connected_polls_;
  Id next_order_ = 1;
  Id next_ = 1, next_public_ = Id{1} << 48, next_rpc_ = 1;

public:
  RouteRegistry() = default;
  RouteRegistry(const RouteRegistry&) = delete;
  RouteRegistry& operator=(const RouteRegistry&) = delete;
  Id create(Ticket ticket) {
    if(next_ == std::numeric_limits<Id>::max()) return 0;
    records_.emplace(next_, Entry{std::move(ticket)});
    return next_++;
  }
  bool retain(Id id) noexcept {
    auto found = records_.find(id);
    if(found == records_.end() || found->second.references == std::numeric_limits<Id>::max()) return false;
    ++found->second.references;
    return true;
  }
  void release(Id id) noexcept {
    auto found = records_.find(id);
    if(found != records_.end() && --found->second.references == 0) records_.erase(found);
  }
  Ticket* get(Id id) noexcept {
    auto found = records_.find(id);
    return found == records_.end() ? nullptr : &found->second.ticket;
  }
  const Ticket* get(Id id) const noexcept {
    auto found = records_.find(id);
    return found == records_.end() ? nullptr : &found->second.ticket;
  }
  Id count() const noexcept { return records_.size(); }
  Id lookup_operation(std::string_view key) const noexcept {
    auto found = operations_.find(key);
    return found == operations_.end() ? 0 : found->second.handle;
  }
  Id lookup_session(Id key) const noexcept {
    auto found = sessions_.find(key);
    return found == sessions_.end() ? 0 : found->second.handle;
  }
  template <class Map, class Key> bool bind(Map& map, Key key, Id id) {
    auto entry = records_.find(id);
    if(entry == records_.end() || entry->second.references == std::numeric_limits<Id>::max()) return false;
    if(next_order_ == std::numeric_limits<Id>::max()) return false;
    auto [found, inserted] = map.try_emplace(std::move(key), Index{id, next_order_});
    if(inserted) ++next_order_;
    auto old = found->second.handle;
    found->second.handle = id;
    ++entry->second.references;
    if(!inserted) release(old);
    return true;
  }
  bool bind_operation(std::string key, Id id) { return bind(operations_, std::move(key), id); }
  bool bind_session(Id key, Id id) { return bind(sessions_, key, id); }
  // Transfer the index's reference to the returned handle; caller releases it.
  template <class Map, class Key> Id detach(Map& map, const Key& key) noexcept {
    auto found = map.find(key);
    if(found == map.end()) return 0;
    auto id = found->second.handle;
    map.erase(found);
    return id;
  }
  Id detach_operation(std::string_view key) noexcept {
    const auto id = detach(operations_, key);
    if(auto* r = get(id); r && r->operation == key) {
      r->context = false;
      r->policy.retire();
    }
    return id;
  }
  Id detach_session(Id key) noexcept { return detach(sessions_, key); }
  const auto& operations() const noexcept { return operations_; }
  const auto& sessions() const noexcept { return sessions_; }
  Id allocate_public() noexcept {
    if(next_public_ > (Id{1} << 63) - 1) return 0;
    return next_public_++;
  }
  Id allocate_rpc() noexcept {
    if(next_rpc_ == std::numeric_limits<Id>::max()) return 0;
    return next_rpc_++;
  }
  bool same_epoch(Id id, const std::string& epoch) const noexcept {
    auto* ticket = get(id);
    if(!ticket || (!ticket->epoch.empty() && ticket->epoch != epoch)) return false;
    auto observed = workers_.find(ticket->target);
    return observed == workers_.end() || observed->second.epoch == epoch;
  }
  const auto& workers() const noexcept { return workers_; }
  const auto& retired() const noexcept { return retired_; }
  void observe_epoch(Id target, std::string epoch, Id sequence) {
    auto observed = workers_.find(target);
    auto& retired = retired_[target];
    if(retired.contains(epoch)) return;
    if(observed == workers_.end()) {
      workers_.emplace(target, Frontier{sequence, std::move(epoch)});
      return;
    }
    auto& current = observed->second;
    if(current.epoch && sequence < current.sequence) return;
    if(current.epoch && *current.epoch != epoch) retired.insert(*current.epoch);
    current.sequence = std::max(sequence, current.sequence);
    current.epoch = std::move(epoch);
  }
  void reject_epoch(Id target, const std::string& epoch, Id sequence) {
    auto observed = workers_.find(target);
    if(observed != workers_.end() && observed->second.epoch && *observed->second.epoch != epoch) return;
    retired_[target].insert(epoch);
    if(observed == workers_.end()) workers_.emplace(target, Frontier{sequence, std::nullopt});
    else {
      observed->second.sequence = std::max(sequence, observed->second.sequence);
      observed->second.epoch.reset();
    }
  }
  Id cursor(Id target, const std::string& epoch) const {
    auto found = cursors_.find({target, epoch});
    return found == cursors_.end() ? 0 : found->second;
  }
  void cursor(Id target, std::string epoch, Id value) { cursors_[{target, std::move(epoch)}] = value; }
  const auto& cursors() const noexcept { return cursors_; }
  void clear_cursors() noexcept { cursors_.clear(); }
  int context_update(Id id, Patch patch) noexcept {
    auto* r = get(id);
    if(!r) return 2;
    if((patch.flags & domain::route_bit(Flag::resolved)) && !r->observed) return 7;
    if(lookup_operation(r->operation) != id || !r->policy.update(std::move(patch))) return 7;
    r->context = true;
    return 0;
  }
  bool context_present(Id id) const noexcept {
    auto* r = get(id);
    return r && r->context && lookup_operation(r->operation) == id;
  }
  void context_erase(Id id) noexcept {
    if(auto* r = get(id)) r->context = false;
  }
  bool consumed(Id session) const noexcept { return consumed_.contains(session); }
  void consume(Id session) {
    if(session) consumed_.insert(session);
  }
  static bool terminal(std::optional<std::string> const& status) noexcept {
    const auto p = status ? contract::parse_process_status(*status) : std::nullopt;
    return p && contract::terminal(*p);
  }
  std::optional<std::string> status(Ticket const& ticket) const {
    auto* current = get(lookup_session(ticket.public_id));
    if(current && current->observed) return current->observed->status;
    return ticket.observed ? std::optional<std::string>{ticket.observed->status} : ticket.policy.status;
  }
  Adoption adopt(Id id, Observation input) {
    auto* r = get(id);
    if(!r) return {2};
    if(!same_epoch(id, input.epoch)) return {3};
    if(lookup_operation(r->operation) != id || consumed(r->public_id)) {
      if(r->policy.has(Flag::control) && lookup_operation(r->operation) == id) release(detach_operation(r->operation));
      return {4};
    }
    auto* current = get(lookup_session(r->public_id));
    auto const* before = current && current->observed ? &*current->observed : r->observed ? &*r->observed : nullptr;
    if(before && domain::snapshot_is_older(input.order, before->order)) input = *before;
    auto public_id = r->public_id;
    if(input.native && !public_id) {
      public_id = allocate_public();
      if(!public_id) return {6};
    }
    auto policy = r->policy;
    Patch patch;
    patch.present = patch.flags = domain::route_bit(Flag::resolved);
    patch.status_present = true;
    patch.status = input.status;
    if(!policy.update(std::move(patch))) return {7};
    if(input.native && !bind_session(public_id, id)) return {6};
    r->epoch = input.epoch;
    r->output = input.output;
    if(input.native) r->native = input.native;
    r->public_id = public_id;
    r->latest.clear();
    r->observed = std::move(input);
    r->policy = std::move(policy);
    r->context = true;
    return {0, public_id, r->observed->value};
  }
  std::vector<ExecutionRecord> execution_records(Id target, bool require_delivery) const {
    std::vector<std::pair<Id, ExecutionRecord>> ordered;
    for(auto const& [operation, index] : operations_) {
      auto const& r = *get(index.handle);
      if(r.target != target) continue;
      auto const& p = r.policy;
      const bool control = p.has(Flag::control), hold = require_delivery || p.has(Flag::transient);
      if((!p.has(Flag::submitted) && !r.native && r.output.empty()) || p.has(Flag::read_only) || (control && p.has(Flag::resolved))) continue;
      std::string state;
      if(control) state = "unknown";
      else if(!r.output.empty() && (!r.native || terminal(status(r)))) {
        if(!hold) continue;
        state = "delivery";
      } else state = r.native && !terminal(status(r)) ? "running" : "unknown";
      const bool privileged = p.has(Flag::privileged);
      ordered.push_back({index.order,
                         {r.operation, r.epoch, std::move(state), r.output,
                          control                ? "control"
                          : r.kind == "shutdown" ? "shutdown"
                          : privileged           ? "privileged"
                                                 : "execution",
                          r.native, hold, control, privileged, privileged && !p.has(Flag::signed_grant)}});
    }
    std::sort(ordered.begin(), ordered.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
    std::vector<ExecutionRecord> result;
    for(auto& item : ordered) result.push_back(std::move(item.second));
    return result;
  }
  using Group = std::pair<Id, std::string>;
  void poll_offline(Id target, std::string const& epoch) { connected_polls_.erase({target, epoch}); }
  std::vector<std::string> poll_connected(Id target, std::string epoch) {
    if(connected_polls_.contains({target, epoch})) return {};
    std::vector<std::string> result;
    for(auto const& [oid, index] : operations_) {
      auto const& r = *get(index.handle);
      if(r.target == target && r.epoch == epoch && std::find(result.begin(), result.end(), r.origin) == result.end()) result.push_back(r.origin);
    }
    connected_polls_.emplace(target, std::move(epoch));
    return result;
  }
  std::set<Group> poll_groups(std::vector<std::string> const& retiring) const {
    std::set<Group> result;
    for(auto const& [sid, index] : sessions_) {
      auto const& r = *get(index.handle);
      result.emplace(r.target, r.epoch);
    }
    for(auto const& [oid, index] : operations_) {
      auto const& r = *get(index.handle);
      if(!r.epoch.empty() && ((r.kind == "execution" && r.policy.has(Flag::submitted) && !r.policy.has(Flag::control)) ||
                              std::find(retiring.begin(), retiring.end(), r.origin) != retiring.end()))
        result.emplace(r.target, r.epoch);
    }
    return result;
  }
  bool work(std::vector<std::string> const& retiring) const {
    for(auto const& [sid, index] : sessions_)
      if(!terminal(status(*get(index.handle)))) return true;
    for(auto const& [oid, index] : operations_) {
      auto const& r = *get(index.handle);
      if((r.kind == "execution" && !r.native && r.output.empty()) ||
         (r.policy.has(Flag::control) && !r.policy.has(Flag::read_only) && !r.policy.has(Flag::resolved)) ||
         (r.policy.has(Flag::transient) && std::find(retiring.begin(), retiring.end(), r.origin) != retiring.end()))
        return true;
    }
    return false;
  }
  EventOwner event_owner(Id target, std::string const& epoch, std::string const& execution, Id session) const noexcept {
    Id id = execution.empty() ? 0 : lookup_operation(execution);
    if(execution.empty() && session) {
      Id order = std::numeric_limits<Id>::max();
      for(auto const& [oid, index] : operations_) {
        auto const& r = *get(index.handle);
        if(r.target == target && r.epoch == epoch && r.native == session && !r.policy.has(Flag::control) && index.order < order) {
          id = index.handle;
          order = index.order;
        }
      }
    }
    auto* r = get(id);
    if(!r || r->target != target || r->epoch != epoch || r->policy.has(Flag::control)) id = 0;
    return {id ? 0U : execution.empty() ? 2U : 1U, id};
  }
  void retire_output(Id id) {
    auto* ticket = get(id);
    if(!ticket) return;
    const auto target = ticket->target, public_id = ticket->public_id;
    const auto epoch = ticket->epoch, output = ticket->output;
    for(auto it = operations_.begin(); it != operations_.end();) {
      auto* r = get(it->second.handle);
      if(r->target != target || r->epoch != epoch || r->output != output || (r->policy.has(Flag::control) && !r->policy.has(Flag::resolved))) {
        ++it;
        continue;
      }
      const auto handle = it->second.handle;
      r->context = false;
      r->policy.retire();
      it = operations_.erase(it);
      release(handle);
    }
    release(detach_session(public_id));
    consume(public_id);
  }
};
}
