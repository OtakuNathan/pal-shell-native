#pragma once
#include "native/contract/receipt.hpp"
#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace pal::shell::service {
// Worker-local retained output metadata. File descriptors remain Engine-owned;
// tokens and associations cannot be shared across Worker instances/epochs.
class WorkerOutputs final {
public:
  enum class Observation { updated, preserved_terminal, invalid_output, invalid_token, token_conflict };
  // Control acknowledgements carry snapshots too, but are not process states.
  using Status = std::variant<contract::ProcessState, contract::ControlStatus>;
  struct Record { contract::LocalOutputId native_id; std::string payload; };
private:
  struct Snapshot {
    std::string token;
    Status status;
    std::string payload;
  };
  struct Entry {
    std::string execution;
    std::optional<Snapshot> snapshot;
  };
  static bool is_terminal(const Status& status) noexcept {
    auto process = std::get_if<contract::ProcessState>(&status);
    return process && contract::terminal(*process);
  }
  std::map<contract::LocalOutputId, Entry> records_;
  auto by_token(std::string_view token) noexcept {
    return std::find_if(records_.begin(), records_.end(), [&](const auto& item) {
      return item.second.snapshot && item.second.snapshot->token == token;
    });
  }
  auto by_token(std::string_view token) const noexcept {
    return std::find_if(records_.begin(), records_.end(), [&](const auto& item) {
      return item.second.snapshot && item.second.snapshot->token == token;
    });
  }
public:
  WorkerOutputs() = default;
  WorkerOutputs(const WorkerOutputs&) = delete;
  WorkerOutputs& operator=(const WorkerOutputs&) = delete;
  [[nodiscard]] std::uint64_t count() const noexcept {
    std::uint64_t count = 0;
    for(const auto& [id, entry] : records_) count += entry.snapshot.has_value();
    return count;
  }
  [[nodiscard]] std::uint64_t active() const noexcept {
    std::uint64_t count = 0;
    for(const auto& [id, entry] : records_) count += entry.snapshot && !is_terminal(entry.snapshot->status);
    return count;
  }
  [[nodiscard]] bool known(contract::LocalOutputId id) const noexcept {
    auto found = records_.find(id);
    return found != records_.end() && found->second.snapshot.has_value();
  }
  [[nodiscard]] bool terminal(contract::LocalOutputId id) const noexcept {
    auto found = records_.find(id);
    return found != records_.end() && found->second.snapshot && is_terminal(found->second.snapshot->status);
  }
  [[nodiscard]] std::string_view token(contract::LocalOutputId id) const noexcept {
    auto found = records_.find(id);
    return found == records_.end() || !found->second.snapshot ? std::string_view{} : found->second.snapshot->token;
  }
  [[nodiscard]] std::string_view execution(contract::LocalOutputId id) const noexcept {
    auto found = records_.find(id);
    return found == records_.end() ? std::string_view{} : found->second.execution;
  }
  void associate(contract::LocalOutputId id, std::string operation) {
    // Zero preserves the legacy no-output failure receipt association. It
    // never becomes a published output, known session, or counted resource.
    records_[id].execution = std::move(operation);
  }
  [[nodiscard]] Observation observe(contract::LocalOutputId id, Status status,
                                     std::string payload, std::string proposed_token) {
    if(!id.present()) return Observation::invalid_output;
    auto found = records_.find(id);
    if(found != records_.end() && found->second.snapshot) {
      auto& current = *found->second.snapshot;
      if(is_terminal(current.status) && !is_terminal(status)) return Observation::preserved_terminal;
      current.payload = std::move(payload);
      current.status = status;
      return Observation::updated;
    }
    if(proposed_token.empty() || proposed_token.size() > 128 || proposed_token.find('\0') != std::string::npos)
      return Observation::invalid_token;
    if(by_token(proposed_token) != records_.end()) return Observation::token_conflict;
    Snapshot snapshot{std::move(proposed_token), status, std::move(payload)};
    if(found != records_.end()) found->second.snapshot.emplace(std::move(snapshot));
    else records_.emplace(id, Entry{"", std::move(snapshot)});
    return Observation::updated;
  }
  [[nodiscard]] std::optional<Record> get(std::string_view token) const {
    auto found = by_token(token);
    if(found == records_.end()) return std::nullopt;
    return Record{found->first, found->second.snapshot->payload};
  }
  // Invoked only after Engine confirms output release. Return the associated
  // operation so the caller can release its independently owned byte budget.
  [[nodiscard]] std::string retire(std::string_view token) noexcept {
    auto found = by_token(token);
    if(found == records_.end()) return {};
    auto operation = std::move(found->second.execution);
    records_.erase(found);
    return operation;
  }
};
}
