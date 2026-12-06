#pragma once
#include "native/domain/observation_snapshot.hpp"
#include "native/domain/observation_work.hpp"
#include <algorithm>
#include <cstring>
#include <memory>
namespace pal::shell::service {
enum class SessionField : std::size_t { committed, transient, watching, watch, status, terminal_delivered, output_failure, target, offsets, count };
inline constexpr std::array session_field_names{
    "committed", "transient", "watching", "watch_generation", "latest_status", "terminal_delivered", "output_failure_reported", "target", "output_offsets"};
static_assert(session_field_names.size() == static_cast<std::size_t>(SessionField::count));
struct SessionValue {
  enum class Kind { missing, null, boolean, number, text, offsets };
  Kind kind = Kind::missing;
  std::uint64_t number = 0, stderr_bytes = 0;
  std::array<char, 64> text{};
  std::size_t size = 0;
  bool stdout_present = false, stderr_present = false;
  bool truth(bool absent = false) const noexcept {
    if(kind == Kind::missing) return absent;
    if(kind == Kind::boolean || kind == Kind::number) return number != 0;
    if(kind == Kind::text) return size != 0;
    return kind == Kind::offsets && (stdout_present || stderr_present);
  }
  std::string_view string() const noexcept { return {text.data(), size}; }
  static SessionValue flag(bool value) noexcept {
    SessionValue result;
    result.kind = Kind::boolean;
    result.number = value;
    return result;
  }
};
struct SessionPatch {
  static constexpr auto count = static_cast<std::size_t>(SessionField::count);
  std::array<SessionValue, count> values{};
  std::array<bool, count> present{};
};
template <class Reply, class Code, std::size_t Capacity> class SessionPolicies final {
  using Id = std::uint64_t;
  using Phase = domain::ObservationCapturePhase;
  struct Work {
    Id ticket, node, watch;
    domain::ObservationWork phase;
    Work(Id ticket, Id node, Id watch) noexcept : ticket(ticket), node(node), watch(watch) {}
    ~Work() { (void)phase.template dispatch<domain::ObservationWork::Event::Invalidate>(); }
  };
  struct Record {
    Id stamp;
    std::array<SessionValue, SessionPatch::count> values;
    Phase phase;
    std::array<std::optional<Work>, 2> work;
    Record(Id id, SessionPatch patch) noexcept : stamp(id) {
      for(std::size_t i = 0; i < SessionPatch::count; ++i)
        if(patch.present[i]) values[i] = patch.values[i];
    }
    ~Record() {
      if(phase.state() == Phase::State::Prepared) (void)phase.template dispatch<Phase::Event::Discard>();
    }
  };
  struct Slot {
    std::string session;
    std::unique_ptr<Record> current, candidate;
  };
  std::array<std::unique_ptr<Slot>, Capacity> slots_{};
  Record* find(Id stamp) noexcept {
    for(auto& slot : slots_)
      if(slot && slot->current && slot->current->stamp == stamp) return slot->current.get();
    return nullptr;
  }
  Record const* find(Id stamp) const noexcept {
    for(auto const& slot : slots_)
      if(slot && slot->current && slot->current->stamp == stamp) return slot->current.get();
    return nullptr;
  }
  Record const* session(std::string_view key) const noexcept {
    for(auto const& slot : slots_)
      if(slot && slot->session == key) return slot->current.get();
    return nullptr;
  }
  Record* session(std::string_view key) noexcept {
    for(auto& slot : slots_)
      if(slot && slot->session == key) return slot->current.get();
    return nullptr;
  }
  static std::optional<std::size_t> field(std::string_view key) noexcept {
    for(std::size_t i = 0; i < session_field_names.size(); ++i)
      if(key == session_field_names[i]) return i;
    return {};
  }
  static SessionValue const& value(Record const& record, SessionField name) noexcept { return record.values[static_cast<std::size_t>(name)]; }
  static bool terminal(Record const& record) noexcept {
    auto const& status = value(record, SessionField::status);
    auto parsed = contract::parse_process_status(status.string());
    return status.kind == SessionValue::Kind::text && parsed && contract::terminal(*parsed);
  }
  static bool work_current(Record const& record, Work const& work, bool preparing, bool finishing = false) noexcept {
    return value(record, SessionField::committed).truth() && value(record, SessionField::watching).truth(true) &&
           value(record, SessionField::watch).number == work.watch &&
           (preparing ? !value(record, SessionField::transient).truth() && !value(record, SessionField::output_failure).truth()
                      : !terminal(record) || (finishing && work.phase.state() == domain::ObservationWork::State::Active));
  }
  static bool valid(SessionPatch const& patch) noexcept {
    using K = SessionValue::Kind;
    for(std::size_t i = 0; i < SessionPatch::count; ++i)
      if(patch.present[i]) {
        auto const& v = patch.values[i];
        if(v.kind == K::missing) continue;
        auto f = static_cast<SessionField>(i);
        if(f == SessionField::status) {
          if(v.kind != K::text && v.kind != K::null) return false;
          if(v.kind == K::text && v.size > v.text.size()) return false;
        } else if(f == SessionField::offsets) {
          if(v.kind != K::offsets) return false;
        } else if(f == SessionField::watch || f == SessionField::target) {
          if(v.kind != K::number) return false;
        } else if(v.kind != K::number && v.kind != K::boolean && v.kind != K::null) return false;
      }
    return true;
  }

public:
  // Tool delivery is one native turn. Host DTO publication is not policy authority.
  Id session_stamp(std::string_view key) const noexcept {
    auto* record = session(key);
    return record ? record->stamp : 0;
  }
  void tool_delivery(Id stamp, bool ready, bool state_only, bool failure, bool terminal, Id out, Id err) noexcept {
    auto* record = find(stamp);
    if(!record) return;
    record->values[static_cast<std::size_t>(SessionField::committed)] = SessionValue::flag(true);
    if(!ready || state_only) return;
    record->values[static_cast<std::size_t>(SessionField::output_failure)] = failure ? SessionValue::flag(true) : SessionValue{};
    if(failure) return;
    if(terminal) record->values[static_cast<std::size_t>(SessionField::terminal_delivered)] = SessionValue::flag(true);
    auto& offsets = record->values[static_cast<std::size_t>(SessionField::offsets)];
    offsets.number = std::max(offsets.number, out);
    offsets.stderr_bytes = std::max(offsets.stderr_bytes, err);
    offsets.kind = SessionValue::Kind::offsets;
    offsets.stdout_present = offsets.stderr_present = true;
  }
  Reply work_begin(std::string_view key, bool preparing, Id node, Id ticket) noexcept {
    auto* record = session(key);
    if(!record) return {Code::missing};
    auto& entry = record->work[preparing ? 1 : 0];
    if(entry) return {Code::refused};
    Work candidate(ticket, node, value(*record, SessionField::watch).number);
    if(!work_current(*record, candidate, preparing)) return {Code::covered};
    entry.emplace(ticket, node, candidate.watch);
    return {Code::ok, ticket, preparing ? 2u : 1u};
  }
  Reply work_info(Id ticket) const noexcept {
    for(auto const& slot : slots_)
      if(slot && slot->current)
        for(std::size_t i = 0; i < 2; ++i) {
          auto const& work = slot->current->work[i];
          if(work && work->ticket == ticket) return {Code::ok, work->node, i + 1};
        }
    return {Code::missing};
  }
  Reply work_start(Id ticket) noexcept {
    for(auto& slot : slots_)
      if(slot && slot->current)
        for(std::size_t i = 0; i < 2; ++i) {
          auto& work = slot->current->work[i];
          if(work && work->ticket == ticket) {
            if(!work_current(*slot->current, *work, i == 1)) return {Code::covered};
            return {work->phase.template dispatch<domain::ObservationWork::Event::Attempt>() ? Code::ok : Code::refused};
          }
        }
    return {Code::missing};
  }
  Reply work_end(Id ticket, bool abort) noexcept {
    for(auto& slot : slots_)
      if(slot && slot->current)
        for(std::size_t i = 0; i < 2; ++i) {
          auto& work = slot->current->work[i];
          if(!work || work->ticket != ticket) continue;
          if(abort && work->phase.state() != domain::ObservationWork::State::Reserved) return {Code::refused};
          const bool accepted = !abort && work_current(*slot->current, *work, i == 1, true);
          auto reply = Reply{accepted ? Code::ok : Code::covered, work->node, i + 1};
          if(abort) (void)work->phase.template dispatch<domain::ObservationWork::Event::Invalidate>();
          else (void)work->phase.template dispatch<domain::ObservationWork::Event::Complete>();
          work.reset();
          return reply;
        }
    return {Code::missing};
  }
  struct Read {
    Reply receipt;
    SessionValue value;
  };
  Reply prepare(std::string key, SessionPatch patch, Id stamp) noexcept {
    if(key.empty() || key.size() > 4096 || key.find('\0') != std::string::npos || !valid(patch)) return {Code::invalid};
    Slot* owner = nullptr;
    std::size_t empty = Capacity;
    for(std::size_t i = 0; i < Capacity; ++i) {
      if(!slots_[i]) {
        empty = i;
        continue;
      }
      if(slots_[i]->session == key) {
        owner = slots_[i].get();
        break;
      }
    }
    if(owner && owner->candidate) return {Code::refused};
    if(!owner && empty == Capacity) return {Code::full};
    auto record = std::unique_ptr<Record>(new(std::nothrow) Record(stamp, std::move(patch)));
    if(!record) return {Code::full};
    if(!owner) {
      auto slot = std::unique_ptr<Slot>(new(std::nothrow) Slot{std::move(key), {}, {}});
      if(!slot) return {Code::full};
      slots_[empty] = std::move(slot);
      owner = slots_[empty].get();
    }
    owner->candidate = std::move(record);
    return {Code::ok, stamp};
  }
  Reply publish(Id stamp) noexcept {
    for(auto& slot : slots_)
      if(slot && slot->candidate && slot->candidate->stamp == stamp) {
        if(!slot->candidate->phase.template dispatch<Phase::Event::Publish>()) return {Code::refused};
        slot->current = std::move(slot->candidate);
        return {};
      }
    return {Code::missing};
  }
  Reply discard(Id stamp) noexcept {
    for(auto& slot : slots_)
      if(slot && slot->candidate && slot->candidate->stamp == stamp) {
        if(!slot->candidate->phase.template dispatch<Phase::Event::Discard>()) return {Code::refused};
        slot->candidate.reset();
        if(!slot->current) slot.reset();
        return {};
      }
    return {Code::missing};
  }
  Read get(Id stamp, std::string_view name) const noexcept {
    auto f = field(name);
    if(!f) return {{Code::invalid}, {}};
    auto* record = find(stamp);
    if(!record) return {{Code::stale_claim}, {}};
    auto v = record->values[*f];
    return {{v.kind == SessionValue::Kind::missing ? Code::missing : Code::ok}, v};
  }
  Reply update(Id stamp, SessionPatch patch) noexcept {
    if(!valid(patch)) return {Code::invalid};
    auto* record = find(stamp);
    if(!record) return {Code::missing};
    auto wi = static_cast<std::size_t>(SessionField::watch), si = static_cast<std::size_t>(SessionField::status);
    if(patch.present[wi] && patch.values[wi].kind != SessionValue::Kind::missing && patch.values[wi].number < record->values[wi].number) return {Code::covered};
    if((terminal(*record) || record->values[si].string() == "terminating") && patch.present[si]) {
      if(patch.values[si].kind != SessionValue::Kind::text) return {Code::covered};
      auto process = contract::parse_process_status(patch.values[si].string());
      const bool same_terminating = record->values[si].string() == "terminating" && patch.values[si].string() == "terminating";
      if(!same_terminating && (!process || !contract::terminal(*process))) return {Code::covered};
    }
    auto oi = static_cast<std::size_t>(SessionField::offsets);
    if(patch.present[oi] && patch.values[oi].kind == SessionValue::Kind::offsets && record->values[oi].kind == SessionValue::Kind::offsets) {
      auto& after = patch.values[oi];
      auto const& before = record->values[oi];
      if(before.stdout_present) {
        after.stdout_present = true;
        after.number = std::max(after.number, before.number);
      }
      if(before.stderr_present) {
        after.stderr_present = true;
        after.stderr_bytes = std::max(after.stderr_bytes, before.stderr_bytes);
      }
    }
    for(std::size_t i = 0; i < SessionPatch::count; ++i)
      if(patch.present[i]) record->values[i] = patch.values[i];
    return {};
  }
  Reply unset(Id stamp, std::string_view name) noexcept {
    auto f = field(name);
    if(!f) return {Code::invalid};
    auto* record = find(stamp);
    if(!record) return {Code::stale_claim};
    if(record->values[*f].kind == SessionValue::Kind::missing) return {Code::missing};
    if(*f == static_cast<std::size_t>(SessionField::watch) || *f == static_cast<std::size_t>(SessionField::status) ||
       *f == static_cast<std::size_t>(SessionField::offsets))
      return {Code::refused};
    record->values[*f] = {};
    return {};
  }
  Reply erase(Id stamp) noexcept {
    for(auto& slot : slots_)
      if(slot && slot->current && slot->current->stamp == stamp) {
        slot.reset();
        return {};
      }
    return {Code::missing};
  }
  bool allows(std::string_view key, Id watch, bool observed_terminal) const noexcept {
    auto* record = session(key);
    if(!record) return false;
    auto const& status = value(*record, SessionField::status);
    return value(*record, SessionField::committed).truth() && !value(*record, SessionField::transient).truth() &&
           !value(*record, SessionField::output_failure).truth() && value(*record, SessionField::watching).truth(true) &&
           watch >= value(*record, SessionField::watch).number && (!(terminal(*record) || status.string() == "terminating") || observed_terminal);
  }
  Reply work(bool filtered, Id target) const noexcept {
    Id result = 0;
    for(auto const& slot : slots_)
      if(slot && slot->current) {
        auto const& record = *slot->current;
        auto const& t = value(record, SessionField::target);
        if(filtered && (t.kind == SessionValue::Kind::null || t.number != target)) continue;
        bool watching = value(record, SessionField::watching).truth(true);
        if(watching || !terminal(record)) result |= 1;
        if(watching && !value(record, SessionField::terminal_delivered).truth() && !value(record, SessionField::output_failure).truth()) result |= 2;
      }
    return {Code::ok, result};
  }
  void clear() noexcept {
    for(auto& slot : slots_) slot.reset();
  }
};
}
