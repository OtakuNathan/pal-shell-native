#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace pal::shell::service {
// Owner-lane transfer retention only. File authorization remains FileRegistry's.
class FileTransfers final {
public:
  static constexpr std::uint64_t maximum_blob = 32 * 1024 * 1024;
  static constexpr std::uint64_t chunk_limit = 128 * 1024;
  enum class Result { ok, capacity, conflict, absent, bounds, digest };
private:
  struct Entry { std::uint64_t size; std::string digest, data; bool complete; };
  std::map<std::string, Entry, std::less<>> entries_;
  std::uint64_t reserved_ = 0, limit_;
public:
  explicit FileTransfers(std::uint64_t limit) noexcept : limit_(limit) {}
  FileTransfers(const FileTransfers&) = delete;
  FileTransfers& operator=(const FileTransfers&) = delete;
  [[nodiscard]] int status(std::string_view token) const noexcept {
    auto found = entries_.find(token);
    return found == entries_.end() ? 0 : found->second.complete ? 2 : 1;
  }
  [[nodiscard]] std::uint64_t size(std::string_view token) const noexcept {
    auto found = entries_.find(token);
    return found == entries_.end() ? 0 : found->second.size;
  }
  void set_limit(std::uint64_t limit) noexcept { limit_ = limit; }
  [[nodiscard]] std::uint64_t reserved() const noexcept { return reserved_; }
  [[nodiscard]] Result begin(std::string token, std::uint64_t size, std::string digest) {
    if(entries_.contains(token)) return Result::conflict;
    if(size > maximum_blob) return Result::bounds;
    if(reserved_ > limit_ || size > limit_ - reserved_) return Result::capacity;
    entries_.emplace(std::move(token), Entry{size, std::move(digest), {}, false});
    reserved_ += size;
    return Result::ok;
  }
  [[nodiscard]] Result store(std::string token, std::string data) {
    if(entries_.contains(token)) return Result::conflict;
    const auto size = data.size();
    if(size > maximum_blob) return Result::bounds;
    if(reserved_ > limit_ || size > limit_ - reserved_) return Result::capacity;
    entries_.emplace(std::move(token), Entry{size, {}, std::move(data), true});
    reserved_ += size;
    return Result::ok;
  }
  // Reserve the replacement before retiring the old receipt. Capacity or
  // allocation failure must leave the original result readable.
  [[nodiscard]] Result replace(std::string_view old_token, std::string token, std::string data) {
    auto old = entries_.find(old_token);
    if(old == entries_.end() || !old->second.complete) return Result::absent;
    if(entries_.contains(token)) return Result::conflict;
    const auto size = data.size(), retained = reserved_ - old->second.size;
    if(size > maximum_blob) return Result::bounds;
    if(retained > limit_ || size > limit_ - retained) return Result::capacity;
    entries_.emplace(std::move(token), Entry{size, {}, std::move(data), true});
    entries_.erase(old);
    reserved_ = retained + size;
    return Result::ok;
  }
  [[nodiscard]] Result append(std::string_view token, std::uint64_t offset, std::string_view chunk) {
    auto found = entries_.find(token);
    if(found == entries_.end() || found->second.complete) return Result::absent;
    auto& item = found->second;
    if(chunk.size() > chunk_limit || offset > item.data.size() || offset > item.size || chunk.size() > item.size - offset)
      return Result::bounds;
    if(offset < item.data.size()) {
      if(std::string_view(item.data).substr(offset, chunk.size()) != chunk) return Result::conflict;
    } else item.data.append(chunk);
    return Result::ok;
  }
  [[nodiscard]] std::uint64_t received(std::string_view token) const noexcept {
    auto found = entries_.find(token);
    return found == entries_.end() ? 0 : found->second.data.size();
  }
  [[nodiscard]] bool ready(std::string_view token) const noexcept {
    auto found = entries_.find(token);
    return found != entries_.end() && !found->second.complete && found->second.data.size() == found->second.size;
  }
  [[nodiscard]] Result finish(std::string_view token, std::string_view digest) noexcept {
    auto found = entries_.find(token);
    if(found == entries_.end() || found->second.complete) return Result::absent;
    if(found->second.data.size() != found->second.size) return Result::bounds;
    if(found->second.digest != digest) return Result::digest;
    found->second.complete = true;
    return Result::ok;
  }
  // pending=true is used only to calculate the upload digest at the crypto ABI.
  [[nodiscard]] std::optional<std::string> read(std::string_view token, bool pending) const {
    auto found = entries_.find(token);
    if(found == entries_.end() || (!pending && !found->second.complete)) return std::nullopt;
    return found->second.data;
  }
  [[nodiscard]] std::optional<std::string> chunk(std::string_view token, std::uint64_t offset) const {
    auto found = entries_.find(token);
    if(found == entries_.end() || !found->second.complete || offset > found->second.size) return std::nullopt;
    return found->second.data.substr(offset, chunk_limit);
  }
  void release(std::string_view token) noexcept {
    auto found = entries_.find(token);
    if(found == entries_.end()) return;
    reserved_ -= found->second.size;
    entries_.erase(found);
  }
};
}
