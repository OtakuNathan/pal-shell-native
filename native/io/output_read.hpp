#pragma once
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <utility>
#include <limits>
#include <string>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace pal::shell::io {
// The receipt describes the physically read prefix. Consumers wanting a
// complete inline snapshot must admit only complete receipts.
struct OutputReadReceipt {
  std::string bytes;
  int error;
  [[nodiscard]] bool complete() const noexcept { return error == 0; }
};

// POSIX uses position-independent reads. On Windows this MUST receive the
// independent read descriptor, never the descriptor used by a writer.
[[nodiscard]] inline OutputReadReceipt read_output(int fd, std::uint64_t length) {
  if(length > std::numeric_limits<std::size_t>::max() || length > std::string{}.max_size()) return {{}, EOVERFLOW};
  if(!length) return {{}, 0};
#ifdef _WIN32
  if(_lseeki64(fd, 0, SEEK_SET) < 0) return {{}, errno ? errno : EIO};
#else
  if(length > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) return {{}, EOVERFLOW};
#endif
  std::string bytes(static_cast<std::size_t>(length), '\0');
  std::size_t offset = 0;
  while(offset < bytes.size()) {
#ifdef _WIN32
    auto count = _read(fd, bytes.data() + offset, static_cast<unsigned>(std::min<std::size_t>(bytes.size() - offset, 65536)));
#else
    auto count = pread(fd, bytes.data() + offset, std::min(bytes.size() - offset, static_cast<std::size_t>(std::numeric_limits<ssize_t>::max())),
                       static_cast<off_t>(offset));
#endif
    if(count < 0 && errno == EINTR) continue;
    if(count <= 0) {
      const int error = count < 0 && errno ? errno : EIO;
      bytes.resize(offset);
      return {std::move(bytes), error};
    }
    offset += static_cast<std::size_t>(count);
  }
  return {std::move(bytes), 0};
}
}
