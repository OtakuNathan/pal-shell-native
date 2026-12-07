#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace pal::shell::service {
// Owner-lane resource registry. An operation reserves its maximum retained
// output before dispatch; only confirmed failure/release returns that budget.
// No transport, Python object, privilege grant, or process lifecycle is owned here.
class OutputReservations final {
public:
  enum class Admission { reserved, existing, capacity, invalid_identity };
private:
  std::set<std::string, std::less<>> operations_;
  const std::uint64_t output_bytes_;
  const std::uint64_t retained_bytes_;
public:
  OutputReservations(std::uint64_t output_bytes, std::uint64_t retained_bytes) noexcept
      : output_bytes_(output_bytes), retained_bytes_(retained_bytes) {}
  OutputReservations(const OutputReservations&) = delete;
  OutputReservations& operator=(const OutputReservations&) = delete;
  [[nodiscard]] bool valid() const noexcept { return output_bytes_ && output_bytes_ <= retained_bytes_; }
  [[nodiscard]] bool available() const noexcept { return valid() && count() < retained_bytes_ / output_bytes_; }
  [[nodiscard]] std::uint64_t count() const noexcept { return operations_.size(); }
  [[nodiscard]] bool contains(std::string_view operation) const noexcept { return operations_.contains(operation); }
  [[nodiscard]] std::uint64_t reserved_bytes() const noexcept { return count() * output_bytes_; }
  [[nodiscard]] Admission reserve(std::string operation) {
    if(operation.empty() || operation.size() > 128 || operation.find('\0') != std::string::npos) return Admission::invalid_identity;
    if(operations_.contains(operation)) return Admission::existing;
    if(!available()) return Admission::capacity;
    operations_.insert(std::move(operation));
    return Admission::reserved;
  }
  [[nodiscard]] bool release(std::string_view operation) noexcept {
    auto found = operations_.find(operation);
    if(found == operations_.end()) return false;
    operations_.erase(found);
    return true;
  }
};
}
