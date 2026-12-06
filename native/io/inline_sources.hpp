#pragma once
#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <system_error>
#include <utility>
#include <variant>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
namespace pal::shell::io {
// Duplicated read ownership, never a reference to a Session's numeric fd.
class InlineDescriptor final {
  int value_ = -1;

public:
  InlineDescriptor() = default;
  explicit InlineDescriptor(int value) noexcept : value_(value) {}
  InlineDescriptor(const InlineDescriptor&) = delete;
  InlineDescriptor& operator=(const InlineDescriptor&) = delete;
  InlineDescriptor(InlineDescriptor&& other) noexcept : value_(other.release()) {}
  InlineDescriptor& operator=(InlineDescriptor&&) = delete;
  int get() const noexcept { return value_; }
  int release() noexcept { return std::exchange(value_, -1); }
  ~InlineDescriptor() {
    if(value_ < 0) return;
#ifdef _WIN32
    const int code = _close(release());
#else
    const int code = ::close(release());
#endif
    if(code) std::fprintf(stderr, "shell inline reader cleanup unconfirmed: %d\n", errno);
  }
};
using InlineDuplicate = std::variant<InlineDescriptor, std::error_code>;
inline InlineDuplicate duplicate_inline_descriptor(int descriptor) noexcept {
  if(descriptor < 0) return std::error_code(EBADF, std::generic_category());
#ifdef _WIN32
  const auto source = reinterpret_cast<HANDLE>(_get_osfhandle(descriptor));
  if(source == INVALID_HANDLE_VALUE) return std::error_code(EBADF, std::generic_category());
  HANDLE duplicate = INVALID_HANDLE_VALUE;
  if(!DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS))
    return std::error_code(static_cast<int>(GetLastError()), std::system_category());
  const int result = _open_osfhandle(reinterpret_cast<intptr_t>(duplicate), _O_RDONLY | _O_BINARY);
  if(result < 0) {
    const int error = errno;
    CloseHandle(duplicate);
    return std::error_code(error, std::generic_category());
  }
#else
  const int result = fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
  if(result < 0) return std::error_code(errno, std::generic_category());
#endif
  return InlineDescriptor{result};
}
struct InlineSources {
  InlineDescriptor out, err;
  std::uint64_t out_size, err_size;
};
}
