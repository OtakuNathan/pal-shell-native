#pragma once
#include "native/contract/identity.hpp"
#include <cerrno>
#include <variant>
#ifdef _WIN32
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pal::shell::io {
// Unknown length is a distinct alternative, not a zero-byte observation.
struct OutputSizeFailure {
  int error;
};
using OutputSizeResult = std::variant<contract::ByteCursor, OutputSizeFailure>;
[[nodiscard]] inline OutputSizeResult size_output(int fd) noexcept {
  if(fd < 0) return OutputSizeFailure{EBADF};
#ifdef _WIN32
  auto size = _filelengthi64(fd);
  if(size < 0) return OutputSizeFailure{errno ? errno : EIO};
  return contract::ByteCursor{static_cast<std::uint64_t>(size)};
#else
  struct stat status{};
  int rc;
  do { rc = fstat(fd, &status); } while(rc < 0 && errno == EINTR);
  if(rc < 0) return OutputSizeFailure{errno ? errno : EIO};
  if(status.st_size < 0) return OutputSizeFailure{EOVERFLOW};
  return contract::ByteCursor{static_cast<std::uint64_t>(status.st_size)};
#endif
}
}
