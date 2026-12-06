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

namespace pal::shell::service {
// Resident owner lane only. Handles and both indexes hold explicit references;
// removing an index cannot destroy a ticket retained by an in-flight reply.
class RouteRegistry final {
public:
  using Id = std::uint64_t;
  struct Ticket {
    Id target = 0, native = 0, public_id = 0;
    std::string epoch, operation, origin, output, kind = "execution", binding, name, latest = "null";
  };
  struct Index { Id handle, order; };
  struct Frontier { Id sequence; std::optional<std::string> epoch; };
private:
  struct Entry { Ticket ticket; Id references = 1; };
  std::map<Id, Entry> records_;
  std::map<std::string, Index, std::less<>> operations_;
  std::map<Id, Index> sessions_;
  std::map<Id, Frontier> workers_;
  std::map<Id, std::set<std::string, std::less<>>> retired_;
  std::map<std::pair<Id, std::string>, Id> cursors_;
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
  template<class Map, class Key> bool bind(Map& map, Key key, Id id) {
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
  template<class Map, class Key> Id detach(Map& map, const Key& key) noexcept {
    auto found = map.find(key);
    if(found == map.end()) return 0;
    auto id = found->second.handle;
    map.erase(found);
    return id;
  }
  Id detach_operation(std::string_view key) noexcept { return detach(operations_, key); }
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
    if(observed == workers_.end()) { workers_.emplace(target, Frontier{sequence, std::move(epoch)}); return; }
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
    else { observed->second.sequence = std::max(sequence, observed->second.sequence); observed->second.epoch.reset(); }
  }
  Id cursor(Id target, const std::string& epoch) const {
    auto found = cursors_.find({target, epoch});
    return found == cursors_.end() ? 0 : found->second;
  }
  void cursor(Id target, std::string epoch, Id value) { cursors_[{target, std::move(epoch)}] = value; }
  const auto& cursors() const noexcept { return cursors_; }
  void clear_cursors() noexcept { cursors_.clear(); }
};
}
