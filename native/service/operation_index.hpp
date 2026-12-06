#pragma once
#include "native/domain/worker_operation.hpp"
#include <cstdint>
#include <map>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace pal::shell::service {
// Per-worker identity authority, accessed only on its owner lane. Fingerprints
// cover canonical method+arguments, including stdin before its body is erased.
// Results/approval/execution lifecycle are separate from identity admission.
class OperationIndex final {
public:
  enum class Admission { created = 0, replay = 1, conflict = 2, capacity = 3, invalid = 4 };
private:
  struct Entry {
    std::string fingerprint;
    std::uint64_t generation;
    domain::WorkerOperation lifecycle{};
    std::string result = "null", error = "null";
  };
  std::map<std::string, Entry, std::less<>> fingerprints_;
  std::uint64_t next_generation_ = 1;
  std::uint64_t limit_;
public:
  explicit OperationIndex(std::uint64_t limit) noexcept : limit_(limit) {}
  OperationIndex(const OperationIndex&) = delete;
  OperationIndex& operator=(const OperationIndex&) = delete;
  [[nodiscard]] bool valid() const noexcept { return limit_ > 0 && limit_ <= 100000; }
  // Shrinking a budget never evicts records or invalidates their receipts.
  [[nodiscard]] bool set_limit(std::uint64_t limit) noexcept {
    if(!limit || limit > 100000) return false;
    limit_ = limit;
    return true;
  }
  [[nodiscard]] std::uint64_t count() const noexcept { return fingerprints_.size(); }
  [[nodiscard]] Admission admit(std::string operation, std::string fingerprint) {
    if(operation.empty() || operation.size() > 128 || operation.find('\0') != std::string::npos || fingerprint.size() != 64)
      return Admission::invalid;
    for(char value : fingerprint)
      if(!((value >= '0' && value <= '9') || (value >= 'a' && value <= 'f'))) return Admission::invalid;
    if(auto previous = fingerprints_.find(operation); previous != fingerprints_.end())
      return previous->second.fingerprint == fingerprint ? Admission::replay : Admission::conflict;
    if(!valid() || count() >= limit_ || next_generation_ == std::numeric_limits<std::uint64_t>::max()) return Admission::capacity;
    fingerprints_.emplace(std::move(operation), Entry{std::move(fingerprint), next_generation_});
    ++next_generation_;
    return Admission::created;
  }
  [[nodiscard]] std::uint64_t generation(std::string_view operation) const noexcept {
    auto found = fingerprints_.find(operation);
    return found == fingerprints_.end() ? 0 : found->second.generation;
  }
  [[nodiscard]] std::optional<std::string_view> fingerprint(std::string_view operation, std::uint64_t generation) const noexcept {
    auto found = fingerprints_.find(operation);
    if(found == fingerprints_.end() || found->second.generation != generation) return std::nullopt;
    return found->second.fingerprint;
  }
  [[nodiscard]] std::optional<std::string_view> state(std::string_view operation, std::uint64_t generation) const noexcept {
    auto entry = current(operation, generation);
    if(!entry) return std::nullopt;
    return entry->lifecycle.wire_state();
  }
  [[nodiscard]] std::optional<std::string_view> payload(std::string_view operation, std::uint64_t generation, bool error) const noexcept {
    auto entry = current(operation, generation);
    if(!entry) return std::nullopt;
    return error ? entry->error : entry->result;
  }
  [[nodiscard]] bool prepare(std::string_view operation, std::uint64_t generation) noexcept {
    auto entry = current(operation, generation);
    return entry && entry->lifecycle.require_approval();
  }
  [[nodiscard]] bool commit(std::string_view operation, std::uint64_t generation) noexcept {
    auto entry = current(operation, generation);
    return entry && entry->lifecycle.commit();
  }
  // Own both buffers before mutation. After the generation check, settlement
  // and payload publication cannot allocate or call external code.
  [[nodiscard]] bool settle(std::string_view operation, std::uint64_t generation,
                            std::string result, std::string error, bool failed) noexcept {
    auto entry = current(operation, generation);
    if(!entry || !entry->lifecycle.settle(failed)) return false;
    entry->result = std::move(result);
    entry->error = std::move(error);
    return true;
  }
  [[nodiscard]] bool replace_result(std::string_view operation, std::uint64_t generation, std::string result) noexcept {
    auto entry = current(operation, generation);
    if(!entry || !entry->lifecycle.replace_result()) return false;
    entry->result = std::move(result);
    return true;
  }
  // Caller must prove no effect was dispatched. Never use for timeout,
  // disconnected reply, unknown execution, completion, or output release.
  [[nodiscard]] bool forget_unsubmitted(std::string_view operation, std::uint64_t generation) noexcept {
    auto found = fingerprints_.find(operation);
    if(found == fingerprints_.end() || found->second.generation != generation) return false;
    if(!found->second.lifecycle.forget_unsubmitted()) return false;
    fingerprints_.erase(found);
    return true;
  }
private:
  Entry* current(std::string_view operation, std::uint64_t generation) noexcept {
    auto found = fingerprints_.find(operation);
    return found == fingerprints_.end() || found->second.generation != generation ? nullptr : &found->second;
  }
  const Entry* current(std::string_view operation, std::uint64_t generation) const noexcept {
    auto found = fingerprints_.find(operation);
    return found == fingerprints_.end() || found->second.generation != generation ? nullptr : &found->second;
  }
};
}
