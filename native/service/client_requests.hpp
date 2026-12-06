#pragma once
#include "native/domain/client_waiter.hpp"
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <type_traits>
#include <utility>

namespace pal::shell::service {
// Asyncio-lane waiter authority, distinct from the UV-lane wire awaiters.
// Value is an owning ABI reference; no callback is invoked by this owner.
template<class Value> class ClientRequests final {
  static_assert(std::is_nothrow_move_constructible_v<Value>);
public:
  using Id = std::uint64_t;
  static constexpr Id maximum_pending = 32;
  enum class Admission { accepted, capacity, closed, legacy_busy, exhausted };
  enum class Classification { waiting, completed, expired, unexpected };
  struct Identity { Id id, generation; };
  struct Begun { Admission result; Identity identity{}; };
  struct Entry {
    Id generation;
    Value value;
    domain::ClientWaiter lifecycle;
    Entry(Id gen, Value owned) : generation(gen), value(std::move(owned)) {}
  };
  struct Snapshot { std::array<Identity, maximum_pending> ids{}; std::size_t count = 0; };
private:
  std::map<Id, Entry> entries_;
  Id sequence_, limit_;
  bool closed_ = false;
public:
  explicit ClientRequests(Id limit = maximum_pending, Id initial_sequence = 0) noexcept : sequence_(initial_sequence), limit_(limit) {}
  ClientRequests(const ClientRequests&) = delete;
  ClientRequests& operator=(const ClientRequests&) = delete;
  ~ClientRequests() { clear(); }
  Id count() const noexcept { return entries_.size(); }
  Id sequence() const noexcept { return sequence_; }
  bool closed() const noexcept { return closed_; }
  void retire() noexcept { closed_ = true; }
  Admission available(bool legacy) const noexcept {
    if(closed_) return Admission::closed;
    if(count() >= limit_ || limit_ > maximum_pending) return Admission::capacity;
    if(legacy && entries_.contains(0)) return Admission::legacy_busy;
    if(sequence_ == std::numeric_limits<Id>::max()) return Admission::exhausted;
    return Admission::accepted;
  }
  Begun begin(bool legacy, Value value) {
    auto result = available(legacy);
    if(result != Admission::accepted) return {result};
    const auto generation = sequence_ + 1;
    const auto id = legacy ? 0 : generation;
    entries_.try_emplace(id, generation, std::move(value));
    sequence_ = generation;
    return {Admission::accepted, {id, generation}};
  }
  Entry* get(Id id) noexcept {
    auto found = entries_.find(id);
    return found == entries_.end() ? nullptr : &found->second;
  }
  Classification classify(Id id) const noexcept {
    auto found = entries_.find(id);
    if(found == entries_.end()) return id > sequence_ ? Classification::unexpected : Classification::expired;
    return found->second.lifecycle.waiting() ? Classification::waiting : Classification::completed;
  }
  bool complete(Identity identity) noexcept {
    auto found = entries_.find(identity.id);
    return found != entries_.end() && found->second.generation == identity.generation && found->second.lifecycle.complete();
  }
  std::optional<Value> finish(Identity identity) noexcept {
    auto found = entries_.find(identity.id);
    if(found == entries_.end() || found->second.generation != identity.generation) return std::nullopt;
    (void)found->second.lifecycle.retire();
    std::optional<Value> value{std::move(found->second.value)};
    entries_.erase(found);
    return value;
  }
  Snapshot snapshot() const noexcept {
    Snapshot result;
    for(const auto& [id, entry] : entries_) result.ids[result.count++] = {id, entry.generation};
    return result;
  }
  const auto& entries() const noexcept { return entries_; }
  void clear() noexcept {
    closed_ = true;
    for(auto& [id, entry] : entries_) (void)entry.lifecycle.retire();
    entries_.clear();
  }
};
}
