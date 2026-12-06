#pragma once
#include "native/domain/remote_gate_generated.hpp"
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace pal::shell::service {
class RemoteGate final {
public:
  using Kind = domain::remote::Kind;
  using Phase = domain::remote::Phase;
  using Event = domain::remote::Event;
  using Epoch = std::optional<std::string>;
  enum class Error { none, retired, epoch, conflict, invalid_operation, approval };
  struct Record {
    std::string operation;
    Epoch epoch;
    Kind kind = Kind::execution;
    Phase phase = Phase::absent;
    std::uint64_t session = 0;
    std::string output;
    bool hold = false, control = false;
    bool restore_unsigned = false; // input-only evidence, consumed by restore()
  };
  struct Snapshot {
    std::string operation, output;
    Epoch epoch;
    std::uint64_t session = 0;
    Event event = Event::missing;
  };
  struct Receipt { Error error = Error::none; bool created = false; };
private:
  std::map<std::string, Record, std::less<>> operations_;
  std::map<std::string, Epoch, std::less<>> retired_;
  Epoch epoch_;
  static bool privileged(Kind k) noexcept { return k == Kind::privileged || k == Kind::shutdown; }
  bool same(const Record& record, const Epoch& epoch) const noexcept {
    return record.epoch == epoch && (!epoch_ || epoch_ == epoch);
  }
  Record* find(std::string_view id) noexcept {
    auto found = operations_.find(id);
    return found == operations_.end() ? nullptr : &found->second;
  }
public:
  RemoteGate() = default;
  RemoteGate(const RemoteGate&) = delete;
  RemoteGate& operator=(const RemoteGate&) = delete;
  Phase advance(std::string_view id, Event event) {
    auto found = operations_.find(id);
    if(found == operations_.end()) return retired_.contains(id) ? Phase::retired : Phase::absent;
    auto& item = found->second;
    auto phase = domain::remote::advance(item.kind, item.hold, item.phase, event);
    if(phase == Phase::retired) {
      retired_.emplace(item.operation, item.epoch); // allocate before erasing evidence
      operations_.erase(found);
    } else item.phase = phase;
    return phase;
  }
  void connected(Epoch epoch) {
    epoch_ = std::move(epoch);
    for(auto it = operations_.begin(); it != operations_.end();) {
      auto& item = (it++)->second;
      if(item.epoch && item.epoch != epoch_) advance(item.operation, Event::epoch_changed);
    }
  }
  void restore(Record record) {
    if(operations_.contains(record.operation) || retired_.contains(record.operation)) return;
    Event event = Event::restore_unknown;
    if(record.restore_unsigned)
      event = record.phase == Phase::prepared ? Event::restore_prepared : Event::restore_unsigned;
    else if(!record.output.empty() && record.phase == Phase::running) event = Event::restore_running;
    else if(!record.output.empty() && record.phase == Phase::delivery) event = Event::restore_delivery;
    record.phase = Phase::absent;
    record.restore_unsigned = false;
    auto id = record.operation;
    operations_.emplace(id, std::move(record));
    advance(id, event);
    if(auto item = find(id); item && epoch_ && item->epoch != epoch_) advance(id, Event::epoch_changed);
  }
  Receipt claim(Record record, bool control = false) {
    const auto& id = record.operation;
    if(retired_.contains(id)) return {Error::retired};
    if(auto item = find(id)) {
      if(item->epoch != record.epoch) return {Error::epoch};
      if(item->kind != record.kind || (control && item->session != record.session)) return {Error::conflict};
      return {};
    }
    record.phase = Phase::absent;
    record.restore_unsigned = false;
    if(!control) record.session = 0;
    record.output.clear();
    record.control = record.kind == Kind::control;
    auto key = id;
    const auto event = privileged(record.kind) ? Event::prepare : Event::claim;
    operations_.emplace(key, std::move(record));
    advance(key, event);
    return {Error::none, true};
  }
  Error bind(std::string_view id, const Epoch& epoch) {
    auto item = find(id);
    if(!item) return Error::none;
    if((item->epoch && item->epoch != epoch) || (epoch_ && epoch_ != epoch)) return Error::epoch;
    item->epoch = epoch;
    return Error::none;
  }
  Receipt sign(std::string_view id, const Epoch& epoch) {
    auto item = find(id);
    if(!item || !privileged(item->kind)) return {Error::invalid_operation};
    if(auto error = bind(id, epoch); error != Error::none) return {error};
    const auto before = item->phase;
    const auto after = advance(id, Event::sign);
    if(before == Phase::preparing) return {Error::approval};
    return {Error::none, after == Phase::signing && before != Phase::signing};
  }
  Error failed(std::string_view id, bool not_started, Epoch epoch) {
    auto item = find(id);
    if(!item) return Error::none;
    if(!epoch || epoch->empty()) epoch = item->epoch;
    if(!item->epoch) {
      if(auto error = bind(id, epoch); error != Error::none) return error;
    }
    if(same(*item, epoch)) advance(id, not_started ? Event::not_started : Event::lost);
    return Error::none;
  }
  void reconcile(std::string_view id, const Epoch& epoch, bool cancel) {
    auto item = find(id);
    if(item && same(*item, epoch)) advance(id, cancel ? Event::cancel_unsigned : Event::query_failed);
  }
  void snapshot(const Snapshot& snapshot, const Epoch& epoch) {
    if(snapshot.epoch != epoch) return;
    for(auto it = operations_.begin(); it != operations_.end();) {
      auto& item = (it++)->second;
      const bool exact = item.operation == snapshot.operation;
      const bool session = snapshot.session && item.session == snapshot.session;
      if(!domain::remote::permitted(item.kind, item.phase, exact, session, same(item, epoch))) continue;
      if(!item.output.empty() && !snapshot.output.empty() && item.output != snapshot.output) continue;
      if(item.session && snapshot.session && item.session != snapshot.session) continue;
      const auto after = domain::remote::advance(item.kind, item.hold, item.phase, snapshot.event);
      if((snapshot.event == Event::running && after == Phase::running) ||
         (snapshot.event == Event::terminal && (after == Phase::delivery || after == Phase::retired)) ||
         (snapshot.event == Event::accepted && after == Phase::retired)) {
        // Own the string before mutating the session evidence.
        auto output = snapshot.output;
        item.output = std::move(output);
        if(!item.session) item.session = snapshot.session;
      }
      advance(item.operation, snapshot.event);
    }
  }
  Error result(std::string_view id, const Epoch& epoch, Event event, bool snapshot_present,
               Snapshot value, bool complete) {
    auto item = find(id);
    if(!item || value.epoch != epoch) return Error::none;
    if(!item->epoch) {
      if(auto error = bind(id, epoch); error != Error::none) return error;
    }
    if(!same(*item, epoch)) return Error::none;
    if(snapshot_present) {
      const bool control = item->kind == Kind::control;
      if(!control) value.operation = std::string(id);
      snapshot(value, epoch);
      if(control && complete) advance(id, Event::control_complete);
    } else advance(id, event);
    return Error::none;
  }
  void release(std::string_view output, const Epoch& epoch) {
    if(output.empty()) return;
    for(auto it = operations_.begin(); it != operations_.end();) {
      auto& item = (it++)->second;
      if(item.output == output && same(item, epoch)) advance(item.operation, Event::release);
    }
  }
  bool busy(const Epoch& epoch, std::uint64_t session) const noexcept {
    for(const auto& [id, item] : operations_)
      if((item.phase == Phase::unknown || item.phase == Phase::unsigned_unknown ||
          (item.control && (item.phase == Phase::submitting || item.phase == Phase::pending))) &&
         item.epoch == epoch && item.session == session) return true;
    return false;
  }
  struct Status { bool has_work; std::vector<std::string> reasons; };
  Status status() const {
    std::set<std::string> reasons;
    for(const auto& [id, record] : operations_) reasons.emplace(domain::remote::public_phase(record.phase));
    return {!operations_.empty(), {reasons.begin(), reasons.end()}};
  }
  const auto& operations() const noexcept { return operations_; }
  const auto& retired() const noexcept { return retired_; }
  const Epoch& epoch() const noexcept { return epoch_; }
};
}
