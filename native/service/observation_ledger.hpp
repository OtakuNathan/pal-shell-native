#pragma once
#include "native/domain/observation_delivery.hpp"
#include <array>
#include <algorithm>
#include <memory>
#include <string>
#include <string_view>

namespace pal::shell::service {
// One host-loop owner. Payload DTOs and physical I/O stay at the host boundary;
// claim generations, delivery decisions and event frontiers belong only here.
class ObservationLedger final {
public:
  using Id = std::uint64_t;
  using State = domain::ObservationDelivery::State;
  enum class Code { ok, invalid, missing, covered, conflict, full, exhausted, refused, stale_claim, closed, wrong_owner };
  struct Reply {
    Code code = Code::ok;
    Id value = 0, generation = 0;
  };
  static constexpr std::size_t capacity = 4096;

private:
  struct Coverage {
    std::string session, key;
    std::optional<Id> frontier;
  };
  struct Node {
    Id id;
    std::size_t coverage;
    std::string identity;
    domain::ObservationCapture capture;
    domain::ObservationDelivery delivery;
    std::optional<domain::ObservationClaim> claim;
    Node(Id number, std::size_t scope, std::string key, domain::ObservationCapture facts) noexcept
        : id(number), coverage(scope), identity(std::move(key)), capture(facts), delivery(facts) {}
  };
  std::array<std::unique_ptr<Coverage>, capacity> coverage_{};
  std::array<std::unique_ptr<Node>, capacity> nodes_{};
  Id next_ = 1;
  bool closed_ = false;
  Node* find(Id id) noexcept {
    for(auto& node : nodes_)
      if(node && node->id == id) return node.get();
    return nullptr;
  }
  Node const* find(Id id) const noexcept {
    for(auto const& node : nodes_)
      if(node && node->id == id) return node.get();
    return nullptr;
  }
  static bool valid(std::string_view value) noexcept { return !value.empty() && value.size() <= 4096 && value.find('\0') == std::string_view::npos; }
  Reply scope(std::string session, std::string key) noexcept {
    if(!valid(session) || !valid(key)) return {Code::invalid};
    std::size_t empty = capacity;
    for(std::size_t i = 0; i < capacity; ++i) {
      if(!coverage_[i]) {
        empty = i;
        continue;
      }
      if(coverage_[i]->key == key) return {coverage_[i]->session == session ? Code::ok : Code::conflict, i};
    }
    if(empty == capacity) return {Code::full};
    auto value = std::unique_ptr<Coverage>(new(std::nothrow) Coverage{std::move(session), std::move(key), {}});
    if(!value) return {Code::full};
    coverage_[empty] = std::move(value);
    return {Code::ok, empty, 1};
  }
  static Reply refused(domain::DeliveryCode code) noexcept { return {code == domain::DeliveryCode::stale_claim ? Code::stale_claim : Code::refused}; }

public:
  ObservationLedger() = default;
  ObservationLedger(ObservationLedger const&) = delete;
  Reply offer(std::string session, std::string key, std::string identity, Id event, Id revision, Id out, Id err) noexcept {
    if(closed_) return {Code::closed};
    if(!valid(identity) || !revision) return {Code::invalid};
    auto entry = scope(std::move(session), std::move(key));
    if(entry.code != Code::ok) return entry;
    struct Rollback {
      std::unique_ptr<Coverage>* created;
      ~Rollback() {
        if(created) created->reset();
      }
    } rollback{entry.generation ? &coverage_[entry.value] : nullptr};
    domain::ObservationCapture capture{
        contract::EventSequence{event}, contract::DeliveryRevision{revision}, {contract::ByteCursor{out}, contract::ByteCursor{err}}};
    std::size_t empty = capacity;
    for(std::size_t i = 0; i < capacity; ++i) {
      if(!nodes_[i]) {
        empty = i;
        continue;
      }
      auto const& node = *nodes_[i];
      if(node.identity != identity) continue;
      if(node.coverage != entry.value || node.capture.event != capture.event || node.capture.bytes.stdout_bytes != capture.bytes.stdout_bytes ||
         node.capture.bytes.stderr_bytes != capture.bytes.stderr_bytes)
        return {Code::conflict};
      // A clock/state refresh cannot rewrite an already captured event revision.
      return {Code::ok, node.id};
    }
    auto const& frontier = coverage_[entry.value]->frontier;
    if(frontier && *frontier >= event) return {Code::covered};
    if(empty == capacity) return {Code::full};
    if(!next_) return {Code::exhausted};
    auto node = std::unique_ptr<Node>(new(std::nothrow) Node(next_, entry.value, std::move(identity), capture));
    if(!node) return {Code::full};
    const auto id = next_++;
    nodes_[empty] = std::move(node);
    rollback.created = nullptr;
    return {Code::ok, id, 1}; // New opaque handle, compensatable before host publication.
  }
  Reply prepared(Id id) noexcept {
    if(closed_) return {Code::closed};
    auto* node = find(id);
    if(!node) return {Code::missing};
    if(node->delivery.state() == State::Prepared) return {};
    auto code = node->delivery.prepared(node->capture);
    return code == domain::DeliveryCode::applied ? Reply{} : refused(code);
  }
  Reply eligible(Id id, bool ready, bool claimed) const noexcept {
    if(closed_) return {Code::closed};
    auto const* node = find(id);
    if(!node) return {Code::missing};
    auto state = node->delivery.state();
    auto const& scope = *coverage_[node->coverage];
    if(scope.frontier && *scope.frontier >= node->capture.event.value()) return {Code::covered};
    if(state != State::Pending && state != State::Prepared && !(claimed && state == State::Claimed)) return {Code::refused};
    if(ready && state == State::Pending) return {Code::refused};
    if(!claimed)
      for(auto const& other : nodes_) {
        if(other && coverage_[other->coverage]->session == scope.session && other->delivery.state() == State::Claimed) return {Code::refused};
      }
    return {Code::ok, 1};
  }
  Reply claim(Id id) noexcept {
    auto allowed = eligible(id, true, false);
    if(allowed.code != Code::ok) return allowed;
    auto* node = find(id);
    auto claim = node->delivery.claim();
    if(!claim) return {Code::refused};
    node->claim = claim;
    return {Code::ok, id, claim->generation.value()};
  }
  Reply finish(Id id, Id generation, bool delivered, bool event_covered = false) noexcept {
    if(closed_) return {Code::closed};
    auto* node = find(id);
    if(!node) return {Code::missing};
    if(!node->claim || node->claim->generation.value() != generation) return {Code::stale_claim};
    auto code = node->delivery.committed(*node->claim, delivered);
    if(code != domain::DeliveryCode::applied) return refused(code);
    // All storage is reserved at offer. L1 completion cannot fail allocation.
    if(delivered || event_covered) {
      auto& frontier = coverage_[node->coverage]->frontier;
      frontier = std::max(frontier.value_or(0), node->capture.event.value());
    }
    return {};
  }
  Reply release(Id id, Id generation) noexcept {
    if(closed_) return {Code::closed};
    auto* node = find(id);
    if(!node) return {Code::missing};
    if(!node->claim || node->claim->generation.value() != generation) return {Code::stale_claim};
    auto code = node->delivery.abandon(*node->claim);
    if(code != domain::DeliveryCode::applied) return refused(code);
    node->claim.reset();
    return {};
  }
  Reply acknowledge(Id id, Id generation) noexcept {
    if(closed_) return {Code::closed};
    auto* node = find(id);
    if(!node) return {Code::missing};
    if(!node->claim || node->claim->generation.value() != generation) return {Code::stale_claim};
    auto code = node->delivery.acknowledge(*node->claim);
    return code == domain::DeliveryCode::applied ? Reply{} : refused(code);
  }
  Reply retire(Id id) noexcept {
    if(closed_) return {Code::closed};
    for(auto& node : nodes_)
      if(node && node->id == id) {
        if(!node->delivery.retire()) return {Code::refused};
        const auto scope = node->coverage;
        node.reset();
        bool used = false;
        for(auto const& other : nodes_) used |= other && other->coverage == scope;
        if(!used && !coverage_[scope]->frontier) coverage_[scope].reset();
        return {};
      }
    return {Code::missing};
  }
  Reply cover(std::string session, std::string key, Id event) noexcept {
    if(closed_) return {Code::closed};
    auto entry = scope(std::move(session), std::move(key));
    if(entry.code != Code::ok) return entry;
    auto& frontier = coverage_[entry.value]->frontier;
    frontier = std::max(frontier.value_or(0), event);
    return {Code::ok, *frontier};
  }
  Reply frontier(std::string const& key) const noexcept {
    if(closed_) return {Code::closed};
    for(auto const& scope : coverage_)
      if(scope && scope->key == key && scope->frontier) return {Code::ok, *scope->frontier};
    return {Code::missing};
  }
  Reply coverage_count() const noexcept {
    Id count = 0;
    for(auto const& scope : coverage_) count += scope && scope->frontier.has_value();
    return {closed_ ? Code::closed : Code::ok, count};
  }
  Reply forget(std::string const& session) noexcept {
    if(closed_) return {Code::closed};
    // Explicit session retirement invalidates every old opaque event/claim ID.
    for(auto& node : nodes_)
      if(node && coverage_[node->coverage]->session == session) node.reset();
    for(auto& scope : coverage_)
      if(scope && scope->session == session) scope.reset();
    return {};
  }
  Reply close() noexcept {
    closed_ = true;
    for(auto& node : nodes_) node.reset();
    for(auto& scope : coverage_) scope.reset();
    return {};
  }
};
}
