#pragma once
#include <cstddef>
#include <span>
#include <cerrno>
#include <algorithm>
#include <limits>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace pal::shell::io {
// An existing, owned output descriptor only. No path resolution or command
// authority. The OS receipt reports the committed prefix even on failure.
struct OutputWriteReceipt {
  std::size_t written;
  int error; // zero only when every offered byte was written
  [[nodiscard]] constexpr bool complete() const noexcept { return error == 0; }
};

[[nodiscard]] inline OutputWriteReceipt append_output(int fd, std::span<const char> bytes) noexcept {
  std::size_t written = 0;
  while(written < bytes.size()) {
#ifdef _WIN32
    const auto remaining = std::min(bytes.size() - written, static_cast<std::size_t>(std::numeric_limits<int>::max()));
    const auto count = _write(fd, bytes.data() + written, static_cast<unsigned>(remaining));
#else
    const auto remaining = std::min(bytes.size() - written, static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()));
    const auto count = ::write(fd, bytes.data() + written, remaining);
#endif
    if(count < 0 && errno == EINTR) continue;
    if(count <= 0) return {written, count < 0 ? errno : EIO};
    written += static_cast<std::size_t>(count);
  }
  return {written, 0};
}
}
