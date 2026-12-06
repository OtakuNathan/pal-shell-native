#pragma once
#include "native/domain/slot_permit.hpp"
#include <cstdint>
#include <exception>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pal::shell::service {
// One Slot owner lane. Waiters/callbacks live at the asyncio ABI; request,
// operation/session exclusion and permit state live only here.
class SlotRequests final {
public:
  using Id = std::uint64_t;
  using Epoch = std::optional<std::string>;
  using Session = std::pair<Epoch, Id>;
  using State = domain::SlotPermit::State;
  enum class Begin { created, duplicate, exhausted };
  enum class Admission { granted, queued, closed, capacity, invalid };
  struct Created { Begin result; Id id = 0; };
private:
  struct Record {
    std::string operation;
    bool guarded = false;
    std::optional<Session> session;
    domain::SlotPermit permit;
    std::optional<std::list<Id>::iterator> position;
  };
  std::map<Id, Record> records_;
  std::map<std::string, Id, std::less<>> operations_;
  std::map<Session, Id> sessions_;
  std::list<Id> queue_, rejected_;
  Id capacity_, queue_limit_, active_ = 0, next_ = 1;
  bool closed_ = false;
  static void require(bool valid) noexcept { if(!valid) std::terminate(); }
  Id grant_next() noexcept {
    if(closed_ || queue_.empty()) return 0;
    auto id = queue_.front();
    auto& record = records_.at(id);
    require(record.permit.grant());
    queue_.pop_front();
    record.position.reset();
    ++active_;
    return id;
  }
public:
  SlotRequests(Id capacity, Id queue_limit) noexcept : capacity_(capacity), queue_limit_(queue_limit) {}
  SlotRequests(const SlotRequests&) = delete;
  SlotRequests& operator=(const SlotRequests&) = delete;
  Id capacity() const noexcept { return capacity_; }
  Id queue_limit() const noexcept { return queue_limit_; }
  void capacity(Id value) noexcept { capacity_ = value; }
  void queue_limit(Id value) noexcept { queue_limit_ = value; }
  Id active() const noexcept { return active_; }
  Id count() const noexcept { return records_.size(); }
  bool closed() const noexcept { return closed_; }
  Created begin(std::string operation, bool guarded) {
    if(guarded && operations_.contains(operation)) return {Begin::duplicate};
    if(next_ == std::numeric_limits<Id>::max()) return {Begin::exhausted};
    const auto id = next_;
    auto [entry, inserted] = records_.try_emplace(id);
    require(inserted);
    entry->second.operation = std::move(operation);
    entry->second.guarded = guarded;
    struct Rollback {
      SlotRequests* owner;
      Id id;
      ~Rollback() noexcept { if(owner) owner->records_.erase(id); }
    } rollback{this, id};
    if(guarded) operations_.emplace(entry->second.operation, id);
    rollback.owner = nullptr;
    ++next_;
    return {Begin::created, id};
  }
  bool claim_session(Id id, Epoch epoch, Id session) {
    auto entry = records_.find(id);
    if(entry == records_.end()) return false;
    Session key{std::move(epoch), session};
    if(entry->second.session) return *entry->second.session == key;
    if(sessions_.contains(key)) return false;
    // Prepare both owning copies before publishing either index.
    auto owned = key;
    sessions_.emplace(std::move(key), id);
    entry->second.session.emplace(std::move(owned));
    return true;
  }
  Admission admit(Id id) {
    auto entry = records_.find(id);
    if(entry == records_.end() || entry->second.permit.state() != State::Idle) return Admission::invalid;
    auto& permit = entry->second.permit;
    if(closed_) { require(permit.reject()); return Admission::closed; }
    if(active_ < capacity_ && queue_.empty()) {
      require(permit.grant()); ++active_; return Admission::granted;
    }
    if(queue_.size() >= queue_limit_) return Admission::capacity;
    queue_.push_back(id);
    entry->second.position = std::prev(queue_.end());
    require(permit.queue());
    return Admission::queued;
  }
  bool acknowledge(Id id) noexcept {
    auto entry = records_.find(id);
    return entry != records_.end() && entry->second.permit.acknowledge();
  }
  Id cancel_permit(Id id) noexcept {
    auto entry = records_.find(id);
    if(entry == records_.end()) return 0;
    auto& record = entry->second;
    const auto state = record.permit.state();
    require(record.permit.cancel());
    if(state == State::Queued) queue_.erase(*record.position);
    if(state == State::Rejected && record.position) rejected_.erase(*record.position);
    record.position.reset();
    if(state == State::Granted || state == State::Active) {
      require(active_ > 0);
      --active_;
      return grant_next();
    }
    return 0;
  }
  Id finish(Id id) noexcept {
    auto entry = records_.find(id);
    if(entry == records_.end()) return 0;
    const auto wake = cancel_permit(id);
    auto& record = entry->second;
    require(record.permit.retire());
    if(record.guarded) {
      auto owner = operations_.find(record.operation);
      require(owner != operations_.end() && owner->second == id);
      operations_.erase(owner);
    }
    if(record.session) {
      auto owner = sessions_.find(*record.session);
      require(owner != sessions_.end() && owner->second == id);
      sessions_.erase(owner);
    }
    records_.erase(entry);
    return wake;
  }
  std::vector<Id> close() {
    // Retain rejected waiters until their scope acknowledges cleanup. ABI
    // allocation failure can retry close without losing notification identity.
    std::vector<Id> rejected(rejected_.begin(), rejected_.end());
    rejected.insert(rejected.end(), queue_.begin(), queue_.end());
    closed_ = true;
    for(auto id : queue_) require(records_.at(id).permit.reject());
    rejected_.splice(rejected_.end(), queue_);
    return rejected;
  }
  const auto& queued() const noexcept { return queue_; }
  const auto& operations() const noexcept { return operations_; }
  const auto& sessions() const noexcept { return sessions_; }
  std::optional<State> state(Id id) const noexcept {
    auto entry = records_.find(id);
    return entry == records_.end() ? std::nullopt : std::optional{entry->second.permit.state()};
  }
};
}
