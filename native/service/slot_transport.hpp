#pragma once
#include "native/domain/slot_transport.hpp"
#include "native/domain/transport_capability.hpp"
#include "native/domain/slot_attachment.hpp"
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <type_traits>
#include <utility>

namespace pal::shell::service {
// Owner-lane generation fence and the sole physical-close authority. State
// transitions do not call Actor/Resource operations. Their owning ABI reference
// destructors may reenter after the corresponding authority has been removed.
template<class Resource, class Actor> class SlotTransport final {
  static_assert(std::is_nothrow_move_constructible_v<Resource> && std::is_nothrow_move_constructible_v<Actor>);
public:
  using Id = std::uint64_t;
  using State = domain::SlotTransport::State;
  using Phase = domain::TransportCapability::State;
  static constexpr std::size_t capacity = 32;
  struct Identity { Id id, generation; };
  enum class Admission { accepted, unavailable, capacity, exhausted };
  struct Acquired { Admission result; Identity identity{}; };
  struct Release { bool removed = false, close_claimed = false; };
  struct Capability {
    Id generation;
    Actor actor;
    domain::TransportCapability lifecycle;
    bool interrupt_pending = false;
    Capability(Id gen, Actor value) : generation(gen), actor(std::move(value)) {}
    bool calling() const noexcept {
      const auto state = lifecycle.state();
      return state == Phase::Calling || state == Phase::CancelledCall || state == Phase::TombstoneCall;
    }
  };
  struct Snapshot { std::array<Identity, capacity> ids{}; std::size_t count = 0; };
private:
  domain::SlotTransport lifecycle_;
  domain::SlotAttachment attachment_;
  std::optional<Resource> resource_;
  std::map<Id, Capability> capabilities_;
  Id generation_ = 0, sequence_ = 0;
  Capability* find(Identity identity) noexcept {
    auto found = capabilities_.find(identity.id);
    return found == capabilities_.end() || found->second.generation != identity.generation ? nullptr : &found->second;
  }
public:
  explicit SlotTransport(Id generation = 0, Id sequence = 0) noexcept : generation_(generation), sequence_(sequence) {}
  SlotTransport(const SlotTransport&) = delete;
  SlotTransport& operator=(const SlotTransport&) = delete;
  State state() const noexcept { return lifecycle_.state(); }
  Id generation() const noexcept { return generation_; }
  bool detached() const noexcept { return attachment_.state() == domain::SlotAttachment::State::Detached; }
  void detach() noexcept { (void)attachment_.detach(); }
  std::size_t count() const noexcept { return capabilities_.size(); }
  std::size_t inflight(Id generation) const noexcept {
    std::size_t count = 0;
    for(const auto& [id, value] : capabilities_) if(value.generation == generation && value.calling()) ++count;
    return count;
  }
  bool publishable() const noexcept {
    return !detached() && state() == State::Closed && generation_ < std::numeric_limits<Id>::max();
  }
  bool publish(Resource resource) noexcept {
    if(!publishable()) return false;
    resource_.emplace(std::move(resource));
    ++generation_;
    return lifecycle_.publish();
  }
  const Resource* resource() const noexcept { return resource_ ? &*resource_ : nullptr; }
  Admission available() const noexcept {
    if(detached() || state() != State::Open) return Admission::unavailable;
    if(count() >= capacity) return Admission::capacity;
    if(sequence_ == std::numeric_limits<Id>::max()) return Admission::exhausted;
    return Admission::accepted;
  }
  Acquired acquire(Actor actor) {
    const auto admitted = available();
    if(admitted != Admission::accepted) return {admitted};
    const auto id = sequence_ + 1;
    capabilities_.try_emplace(id, generation_, std::move(actor));
    sequence_ = id;
    return {Admission::accepted, {id, generation_}};
  }
  const Resource* begin(Identity identity) noexcept {
    auto* capability = find(identity);
    if(identity.generation != generation_ || !capability ||
       (state() != State::Open && state() != State::Retiring) || !capability->lifecycle.begin()) return nullptr;
    return resource();
  }
  bool end(Identity identity) noexcept {
    auto* capability = find(identity);
    return capability && capability->lifecycle.end();
  }
  Release release(Identity identity, bool reuse) noexcept {
    auto* capability = find(identity);
    if(!capability || capability->calling()) return {};
    if(identity.generation == generation_ && state() == State::Open &&
       (!reuse || capability->lifecycle.state() != Phase::Live)) {
      (void)lifecycle_.retire();
      for(auto& [id, other] : capabilities_) {
        if(id != identity.id && other.generation == generation_ && other.lifecycle.cancel()) other.interrupt_pending = true;
      }
    }
    (void)capability->lifecycle.release();
    // Remove authority before releasing Actor: its ABI destructor may reenter.
    auto removed = capabilities_.extract(identity.id);
    bool claim = false;
    if(identity.generation == generation_ && state() == State::Retiring) {
      bool current = false;
      for(const auto& [id, value] : capabilities_) current |= value.generation == generation_;
      if(!current) claim = lifecycle_.graceful();
    }
    return {true, claim};
  }
  bool force(Id generation) noexcept {
    if(generation != generation_ || (state() != State::Open && state() != State::Retiring)) return false;
    if(state() == State::Open) (void)lifecycle_.retire();
    for(auto& [id, value] : capabilities_) {
      if(value.generation == generation_ && value.lifecycle.revoke()) value.interrupt_pending = true;
    }
    return lifecycle_.force();
  }
  Snapshot interrupts() const noexcept {
    Snapshot result;
    for(const auto& [id, value] : capabilities_) if(value.interrupt_pending) result.ids[result.count++] = {id, value.generation};
    return result;
  }
  Actor* actor(Identity identity) noexcept {
    auto* capability = find(identity);
    return capability ? &capability->actor : nullptr;
  }
  void acknowledge_interrupt(Identity identity) noexcept {
    if(auto* capability = find(identity)) capability->interrupt_pending = false;
  }
  const Resource* start_close(Id generation) noexcept {
    if(generation != generation_ || inflight(generation) != 0 || !lifecycle_.beginclose()) return nullptr;
    return resource();
  }
  bool settle(Id generation, bool detached) noexcept {
    if(generation != generation_) return false;
    if(detached) {
      if(inflight(generation) != 0 || !lifecycle_.detached()) return false;
      // Publish Closed and empty storage before any ABI finalizer can reenter.
      auto removed = std::move(resource_);
      resource_.reset();
    } else if(!lifecycle_.uncertain()) return false;
    return true;
  }
  const auto& capabilities() const noexcept { return capabilities_; }
};
}
