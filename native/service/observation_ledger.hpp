#pragma once
#include "native/domain/observation_delivery.hpp"
#include "native/domain/observation_snapshot.hpp"
#include "native/service/session_policy.hpp"
#include "native/service/pending_outputs.hpp"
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
  using Policies = SessionPolicies<Reply, Code, capacity>;
  using PolicyRead = typename Policies::Read;
  using Outputs = PendingOutputs<Reply, Code, capacity>;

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
    Id observed_watch = 0;
    bool observed_terminal = false;
    Node(Id number, std::size_t scope, std::string key, domain::ObservationCapture facts) noexcept
        : id(number), coverage(scope), identity(std::move(key)), capture(facts), delivery(facts) {}
  };
  struct Snapshot {
    Id stamp, revision;
    domain::ObservationProjection projection;
    domain::ObservationOrder order;
    domain::ObservationCapturePhase phase;
    Snapshot(Id token, Id version, domain::ObservationProjection value, domain::ObservationOrder captured) noexcept
        : stamp(token), revision(version), projection(std::move(value)), order(captured) {}
    ~Snapshot() {
      if(phase.state() == domain::ObservationCapturePhase::State::Prepared) (void)phase.dispatch<domain::ObservationCapturePhase::Event::Discard>();
    }
  };
  struct SnapshotOwner {
    std::string session;
    std::unique_ptr<Snapshot> current, candidate;
  };
  std::array<std::unique_ptr<Coverage>, capacity> coverage_{};
  std::array<std::unique_ptr<Node>, capacity> nodes_{};
  std::array<std::unique_ptr<SnapshotOwner>, capacity> snapshots_{};
  Policies policies_;
  Outputs outputs_;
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
  Reply pending_prepare(std::string call, std::string turn, std::string recovery, PendingInput facts, unsigned flags) noexcept {
    if(closed_) return {Code::closed};
    if(!next_) return {Code::exhausted};
    facts.session_stamp = policies_.session_stamp(std::to_string(facts.session));
    auto reply = outputs_.prepare(next_, std::move(call), std::move(turn), std::move(recovery), std::move(facts), flags);
    if(reply.code == Code::ok) ++next_;
    return reply;
  }
  Reply pending_publish(Id stamp) noexcept { return closed_ ? Reply{Code::closed} : outputs_.publish(stamp); }
  Reply pending_discard(Id stamp) noexcept { return closed_ ? Reply{Code::closed} : outputs_.discard(stamp); }
  Reply pending_flags(Id stamp) const noexcept { return closed_ ? Reply{Code::closed} : outputs_.flags(stamp); }
  Reply pending_mark(Id stamp, unsigned flag) noexcept { return closed_ ? Reply{Code::closed} : outputs_.mark(stamp, flag); }
  Reply pending_reserve(Id stamp, Id limit) noexcept { return closed_ ? Reply{Code::closed} : outputs_.reserve(stamp, limit); }
  Reply pending_erase(Id stamp) noexcept { return closed_ ? Reply{Code::closed} : outputs_.erase(stamp); }
  Reply pending_clear() noexcept {
    if(closed_) return {Code::closed};
    outputs_.clear();
    return {};
  }
  Reply pending_work(bool filtered, Id target) const noexcept { return closed_ ? Reply{Code::closed} : outputs_.work(filtered, target); }
  Reply pending_matching(PendingInput const& facts, bool retire) noexcept { return closed_ ? Reply{Code::closed} : outputs_.matching(facts, retire); }
  Reply pending_commit(Id stamp) noexcept {
    if(closed_) return {Code::closed};
    bool attached = false;
    auto reply = outputs_.commit(stamp, [&](Outputs::Record const& entry, PendingAction action) {
      auto const& facts = entry.facts;
      const auto session = std::to_string(facts.session);
      attached = facts.session_stamp && policies_.session_stamp(session) == facts.session_stamp;
      if(!attached) return Code::ok;
      if(action == PendingAction::live || action == PendingAction::terminal) {
        auto covered = cover(session, facts.coverage_epoch + ":" + session, facts.sequence);
        if(covered.code != Code::ok) return covered.code;
      }
      policies_.tool_delivery(facts.session_stamp, action != PendingAction::wait, action == PendingAction::state, action == PendingAction::failure,
                              facts.terminal, facts.out, facts.err);
      return Code::ok;
    });
    if(reply.code == Code::ok && attached) reply.value |= 64;
    return reply;
  }
  Reply work_begin(std::string session, bool preparing, Id node) noexcept {
    if(closed_) return {Code::closed};
    if(!next_) return {Code::exhausted};
    if(preparing) {
      auto allowed = eligible(node, false, true);
      if(allowed.code != Code::ok) return allowed;
      auto* event = find(node);
      if(event->delivery.state() != State::Pending || coverage_[event->coverage]->session != session) return {Code::refused};
    }
    auto reply = policies_.work_begin(session, preparing, node, next_);
    if(reply.code == Code::ok) {
      ++next_;
      reply.generation = node;
    }
    return reply;
  }
  Reply work_start(Id ticket) noexcept {
    if(closed_) return {Code::closed};
    auto info = policies_.work_info(ticket);
    if(info.code != Code::ok) return info;
    if(info.generation == 2) {
      auto allowed = eligible(info.value, false, true);
      if(allowed.code != Code::ok) return allowed;
    }
    return policies_.work_start(ticket);
  }
  Reply work_finish(Id ticket) noexcept {
    if(closed_) return {Code::closed};
    auto reply = policies_.work_end(ticket, false);
    if(reply.code != Code::ok) return reply;
    if(reply.generation == 2) {
      auto allowed = eligible(reply.value, false, true);
      if(allowed.code != Code::ok) return allowed;
      if(find(reply.value)->delivery.state() != State::Pending) return {Code::refused};
    }
    return {Code::ok};
  }
  Reply work_abort(Id ticket) noexcept { return closed_ ? Reply{Code::closed} : policies_.work_end(ticket, true); }
  Reply ready() const noexcept {
    if(closed_) return {Code::closed};
    for(auto const& node : nodes_)
      if(node && eligible(node->id, true, false).code == Code::ok) return {Code::ok, 1};
    return {};
  }
  Reply session_prepare(std::string key, SessionPatch patch) noexcept {
    if(closed_) return {Code::closed};
    if(!next_) return {Code::exhausted};
    auto reply = policies_.prepare(std::move(key), std::move(patch), next_);
    if(reply.code == Code::ok) ++next_;
    return reply;
  }
  Reply session_publish(Id stamp) noexcept { return closed_ ? Reply{Code::closed} : policies_.publish(stamp); }
  Reply session_discard(Id stamp) noexcept { return closed_ ? Reply{Code::closed} : policies_.discard(stamp); }
  PolicyRead session_get(Id stamp, std::string_view field) const noexcept { return closed_ ? PolicyRead{{Code::closed}, {}} : policies_.get(stamp, field); }
  Reply session_update(Id stamp, SessionPatch patch) noexcept { return closed_ ? Reply{Code::closed} : policies_.update(stamp, std::move(patch)); }
  Reply session_erase(Id stamp) noexcept { return closed_ ? Reply{Code::closed} : policies_.erase(stamp); }
  Reply session_unset(Id stamp, std::string_view field) noexcept { return closed_ ? Reply{Code::closed} : policies_.unset(stamp, field); }
  Reply session_work(bool filtered, Id target) const noexcept { return closed_ ? Reply{Code::closed} : policies_.work(filtered, target); }
  Reply session_scope(std::string_view key) const noexcept { return closed_ ? Reply{Code::closed} : Reply{Code::ok, policies_.session_stamp(key)}; }
  Reply capture(std::string session, domain::ObservationSnapshotInput input) noexcept {
    if(closed_) return {Code::closed};
    if(!valid(session)) return {Code::invalid};
    auto projected = domain::observation_projection(std::move(input));
    if(!projected) return {Code::invalid};
    SnapshotOwner* owner = nullptr;
    std::size_t empty = capacity;
    for(std::size_t i = 0; i < capacity; ++i) {
      if(!snapshots_[i]) {
        empty = i;
        continue;
      }
      if(snapshots_[i]->session == session) {
        owner = snapshots_[i].get();
        break;
      }
    }
    Id revision = 1;
    if(owner) {
      if(owner->candidate) return {Code::refused};
      if(owner->current) {
        if(domain::snapshot_is_older(projected->order, owner->current->order)) return {Code::covered};
        const bool changed = owner->current->projection != projected->projection;
        revision = owner->current->revision;
        if(changed && revision == std::numeric_limits<Id>::max()) return {Code::exhausted};
        revision += changed;
      }
    } else if(empty == capacity) return {Code::full};
    if(!next_) return {Code::exhausted};
    auto candidate = std::unique_ptr<Snapshot>(new(std::nothrow) Snapshot(next_, revision, std::move(projected->projection), projected->order));
    if(!candidate) return {Code::full};
    if(!owner) {
      auto created = std::unique_ptr<SnapshotOwner>(new(std::nothrow) SnapshotOwner{std::move(session), {}, {}});
      if(!created) return {Code::full};
      snapshots_[empty] = std::move(created);
      owner = snapshots_[empty].get();
    }
    owner->candidate = std::move(candidate);
    return {Code::ok, next_++, revision};
  }
  Reply publish_capture(Id stamp) noexcept {
    if(closed_) return {Code::closed};
    for(auto& owner : snapshots_)
      if(owner && owner->candidate && owner->candidate->stamp == stamp) {
        if(!owner->candidate->phase.dispatch<domain::ObservationCapturePhase::Event::Publish>()) return {Code::refused};
        owner->current = std::move(owner->candidate);
        return {};
      }
    return {Code::missing};
  }
  Reply discard_capture(Id stamp) noexcept {
    if(closed_) return {Code::closed};
    for(auto& owner : snapshots_)
      if(owner && owner->candidate && owner->candidate->stamp == stamp) {
        if(!owner->candidate->phase.dispatch<domain::ObservationCapturePhase::Event::Discard>()) return {Code::refused};
        owner->candidate.reset();
        if(!owner->current) owner.reset();
        return {};
      }
    return {Code::missing};
  }
  Reply matches_snapshot(std::string session, domain::ObservationSnapshotInput input) const noexcept {
    if(closed_) return {Code::closed};
    auto projected = domain::observation_projection(std::move(input));
    if(!projected) return {Code::invalid};
    for(auto const& owner : snapshots_)
      if(owner && owner->session == session && owner->current) return {owner->current->projection == projected->projection ? Code::ok : Code::refused};
    return {Code::missing};
  }
  Reply offer(std::string session, std::string key, std::string identity, Id event, Id revision, Id out, Id err, Id watch = 0, bool terminal = false) noexcept {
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
    node->observed_watch = watch;
    node->observed_terminal = terminal;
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
    if(!policies_.allows(scope.session, node->observed_watch, node->observed_terminal)) return {Code::refused};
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
    for(auto& owner : snapshots_)
      if(owner && owner->session == session) owner.reset();
    return {};
  }
  Reply close() noexcept {
    closed_ = true;
    for(auto& node : nodes_) node.reset();
    for(auto& scope : coverage_) scope.reset();
    for(auto& owner : snapshots_) owner.reset();
    policies_.clear();
    outputs_.clear();
    return {};
  }
};
}
