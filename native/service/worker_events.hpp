#pragma once
#include "native/contract/receipt.hpp"
#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace pal::shell::service {
// Owner-lane latest-event mailbox. Its cursor counts every observation,
// including an unwatched observation that removes the retained event.
class WorkerEvents final {
public:
  struct Record {
    contract::WorkerEventCursor cursor;
    std::string payload;
    std::string execution;
  };
  enum class Publication { retained, removed, invalid_output, exhausted };
  static constexpr std::uint64_t maximum_cursor = (std::uint64_t{1} << 63) - 1;
private:
  std::map<contract::LocalOutputId, Record> latest_;
  std::uint64_t cursor_;
public:
  explicit WorkerEvents(std::uint64_t initial = 0) noexcept : cursor_(initial) {}
  WorkerEvents(const WorkerEvents&) = delete;
  WorkerEvents& operator=(const WorkerEvents&) = delete;
  [[nodiscard]] std::uint64_t cursor() const noexcept { return cursor_; }
  [[nodiscard]] std::uint64_t count() const noexcept { return latest_.size(); }
  [[nodiscard]] Publication publish(contract::LocalOutputId output, contract::ProcessState process, bool watching,
                                     std::string payload, std::string execution) {
    if(!output.present()) return Publication::invalid_output;
    if(cursor_ >= maximum_cursor) return Publication::exhausted;
    const auto next = cursor_ + 1;
    if(watching || contract::terminal(process)) {
      latest_.insert_or_assign(output, Record{contract::WorkerEventCursor{next}, std::move(payload), std::move(execution)});
      cursor_ = next;
      return Publication::retained;
    }
    latest_.erase(output);
    cursor_ = next;
    return Publication::removed;
  }
  // A late initial receipt may identify an already-published terminal event.
  // Association never creates an event and never advances its cursor.
  [[nodiscard]] bool associate(contract::LocalOutputId output, std::string execution) noexcept {
    auto found = latest_.find(output);
    if(found == latest_.end()) return false;
    found->second.execution = std::move(execution);
    return true;
  }
  [[nodiscard]] bool discard(contract::LocalOutputId output) noexcept { return latest_.erase(output) != 0; }
  [[nodiscard]] bool after(contract::WorkerEventCursor cursor) const noexcept {
    for(const auto& [output, record] : latest_)
      if(record.cursor > cursor) return true;
    return false;
  }
  [[nodiscard]] std::vector<Record> page(contract::WorkerEventCursor after, std::uint64_t limit) const {
    std::vector<Record> records;
    for(const auto& [output, record] : latest_)
      if(record.cursor > after) records.push_back(record);
    std::sort(records.begin(), records.end(), [](const auto& a, const auto& b) { return a.cursor < b.cursor; });
    if(records.size() > limit) records.resize(static_cast<std::size_t>(limit));
    return records;
  }
};
}
