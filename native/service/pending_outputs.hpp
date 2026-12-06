#pragma once
#include "native/domain/pending_output.hpp"
#include "native/domain/observation_snapshot.hpp"
#include <memory>
#include <limits>
namespace pal::shell::service {
struct PendingInput {
  std::uint64_t session = 0, target = 0, out = 0, err = 0, sequence = 0, session_stamp = 0;
  std::string coverage_epoch = "local";
  domain::ObservationScalar epoch{nullptr}, output{nullptr};
  bool terminal = false;
  bool same_output(PendingInput const& other) const noexcept { return target == other.target && epoch == other.epoch && output == other.output; }
};
enum class PendingAction : std::uint64_t { wait, borrowed, state, failure, live, terminal };
template <class Reply, class Code, std::size_t Capacity> class PendingOutputs final {
  using Id = std::uint64_t;
  using Phase = domain::PendingOutputPhase;
  using Publication = domain::ObservationCapturePhase;

public:
  enum Flag : unsigned { prepared = 1, delivered = 2, failed = 4, covers = 8, borrowed = 16, raw = 32 };
  struct Record {
    Id stamp;
    std::string call, turn, recovery;
    PendingInput facts;
    unsigned flags;
    Id reservation = 0;
    Phase phase;
    Publication publication;
    Record(Id stamp, std::string call, std::string turn, std::string recovery, PendingInput facts, unsigned flags) noexcept
        : stamp(stamp), call(std::move(call)), turn(std::move(turn)), recovery(std::move(recovery)), facts(std::move(facts)), flags(flags) {
      if(flags & prepared) (void)phase.template dispatch<Phase::Event::Prepare>();
      if(flags & failed) (void)phase.template dispatch<Phase::Event::Fail>();
      if(flags & delivered) (void)phase.template dispatch<Phase::Event::RecordDelivery>();
    }
    ~Record() { (void)phase.template dispatch<Phase::Event::Retire>(); }
  };

private:
  struct Slot {
    std::unique_ptr<Record> current, candidate;
  };
  std::array<Slot, Capacity> slots_{};
  static bool valid(std::string_view key, bool empty = false) noexcept {
    return (empty || !key.empty()) && key.size() <= 4096 && key.find('\0') == std::string_view::npos;
  }
  Record* find(Id stamp) noexcept {
    for(auto& slot : slots_)
      if(slot.current && slot.current->stamp == stamp) return slot.current.get();
    return nullptr;
  }
  Record const* find(Id stamp) const noexcept {
    for(auto const& slot : slots_)
      if(slot.current && slot.current->stamp == stamp) return slot.current.get();
    return nullptr;
  }
  Record* by_call(std::string_view key) noexcept {
    for(auto& slot : slots_)
      if(slot.current && slot.current->call == key) return slot.current.get();
    return nullptr;
  }
  void ancestry(Record const& first, bool reader) noexcept {
    // Copy before erase; cycles and cross-turn borrowed chains cannot escape this bound.
    std::string key = first.call, turn = first.turn;
    for(std::size_t n = 0; n < Capacity; ++n) {
      auto* entry = by_call(key);
      if(!entry || (reader && (!(entry->flags & borrowed) || entry->turn != turn))) return;
      key = entry->recovery;
      (void)erase(entry->stamp);
    }
  }

public:
  Reply prepare(Id stamp, std::string call, std::string turn, std::string recovery, PendingInput facts, unsigned flags) noexcept {
    if(!valid(call) || !valid(turn, true) || !valid(recovery, true) || flags > 63) return {Code::invalid};
    if(facts.out > std::numeric_limits<Id>::max() - facts.err) return {Code::invalid};
    Slot* owner = nullptr;
    for(auto& slot : slots_) {
      if((slot.current && slot.current->call == call) || (slot.candidate && slot.candidate->call == call)) {
        owner = &slot;
        break;
      }
      if(!slot.current && !slot.candidate && !owner) owner = &slot;
    }
    if(!owner) return {Code::full};
    if(owner->candidate) return {Code::refused};
    auto record = std::unique_ptr<Record>(new(std::nothrow) Record(stamp, std::move(call), std::move(turn), std::move(recovery), std::move(facts), flags));
    if(!record) return {Code::full};
    if((flags & raw) && record->facts.target) record->reservation = record->facts.out + record->facts.err;
    owner->candidate = std::move(record);
    return {Code::ok, stamp};
  }
  Reply publish(Id stamp) noexcept {
    for(auto& slot : slots_)
      if(slot.candidate && slot.candidate->stamp == stamp) {
        if(!slot.candidate->publication.template dispatch<Publication::Event::Publish>()) return {Code::refused};
        slot.current = std::move(slot.candidate);
        return {};
      }
    return {Code::missing};
  }
  Reply discard(Id stamp) noexcept {
    for(auto& slot : slots_)
      if(slot.candidate && slot.candidate->stamp == stamp) {
        (void)slot.candidate->publication.template dispatch<Publication::Event::Discard>();
        slot.candidate.reset();
        return {};
      }
    return {Code::missing};
  }
  Reply flags(Id stamp) const noexcept {
    auto* entry = find(stamp);
    return entry ? Reply{Code::ok, entry->flags, entry->facts.session_stamp} : Reply{Code::missing};
  }
  Reply mark(Id stamp, unsigned flag) noexcept {
    auto* entry = find(stamp);
    if(!entry) return {Code::missing};
    bool accepted = false;
    if(flag == prepared) accepted = entry->phase.template dispatch<Phase::Event::Prepare>();
    if(flag == failed) accepted = entry->phase.template dispatch<Phase::Event::Fail>();
    if(flag == delivered) accepted = entry->phase.template dispatch<Phase::Event::RecordDelivery>();
    if(flag == raw) {
      accepted = true;
      // An explicitly supplied owning raw DTO skips download admission but must
      // count against future reads. A capacity-failure diagnostic owns no bytes.
      if(entry->facts.target && !(entry->flags & failed) && !entry->reservation) entry->reservation = entry->facts.out + entry->facts.err;
    }
    if(!accepted) return {Code::refused};
    entry->flags |= flag;
    return {};
  }
  Reply reserve(Id stamp, Id limit) noexcept {
    auto* entry = find(stamp);
    if(!entry) return {Code::missing};
    if(!entry->facts.target) return {};
    Id remaining = limit;
    for(auto const& slot : slots_)
      if(slot.current && slot.current.get() != entry) {
        if(slot.current->reservation > remaining) return {Code::full};
        remaining -= slot.current->reservation;
      }
    const Id incoming = entry->facts.out + entry->facts.err;
    if(incoming > remaining) return {Code::full};
    entry->reservation = incoming;
    return {};
  }
  Reply erase(Id stamp) noexcept {
    for(auto& slot : slots_)
      if(slot.current && slot.current->stamp == stamp) {
        slot.current.reset();
        return {};
      }
    return {Code::missing};
  }
  Reply work(bool filtered, Id target) const noexcept {
    Id value = 0, count = 0;
    for(auto const& slot : slots_)
      if(slot.current && (!filtered || slot.current->facts.target == target)) {
        ++count;
        value |= 1;
        if(!(slot.current->flags & delivered)) value |= 2;
      }
    return {Code::ok, value, count};
  }
  Reply matching(PendingInput const& facts, bool retire) noexcept {
    Id count = 0;
    for(auto& slot : slots_)
      if(slot.current && slot.current->facts.same_output(facts)) {
        ++count;
        if(retire) slot.current.reset();
      }
    return {Code::ok, count};
  }
  template <class Apply> Reply commit(Id stamp, Apply apply) noexcept {
    auto* entry = find(stamp);
    if(!entry) return {Code::missing};
    const bool reader = entry->flags & borrowed;
    if(!(entry->flags & (prepared | failed))) {
      if(!reader) {
        auto code = apply(*entry, PendingAction::wait);
        if(code != Code::ok) return {code};
      }
      return {Code::ok, static_cast<Id>(reader ? PendingAction::borrowed : PendingAction::wait)};
    }
    if(!entry->phase.template dispatch<Phase::Event::Commit>()) return {Code::refused};
    entry->flags |= delivered;
    PendingAction action = reader                     ? PendingAction::borrowed
                           : !(entry->flags & covers) ? PendingAction::state
                           : entry->flags & failed    ? PendingAction::failure
                           : entry->facts.terminal    ? PendingAction::terminal
                                                      : PendingAction::live;
    if(!reader) {
      auto code = apply(*entry, action);
      if(code != Code::ok) return {code};
    }
    if(reader && !(entry->flags & failed)) ancestry(*entry, true);
    else if(action == PendingAction::state) (void)erase(stamp);
    else if(action == PendingAction::live) ancestry(*entry, false);
    else if(action == PendingAction::failure) {
      for(auto& slot : slots_)
        if(slot.current && slot.current->stamp != stamp && (slot.current->flags & (delivered | failed)) == (delivered | failed) &&
           slot.current->facts.same_output(entry->facts))
          slot.current.reset();
    }
    return {Code::ok, static_cast<Id>(action)};
  }
  void clear() noexcept {
    for(auto& slot : slots_) {
      slot.current.reset();
      slot.candidate.reset();
    }
  }
};
}
