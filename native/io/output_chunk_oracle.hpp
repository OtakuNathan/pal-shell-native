#pragma once
// Explicit legacy build only: preserve the former Python thread-pool read
// behavior as a synchronous oracle, never as a production error fallback.
#include <uv.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <cstdint>
#include <string>
#include <utility>
namespace pal::shell::io {
struct OracleChunkReceipt { std::string bytes; int error; };
inline OracleChunkReceipt read_chunk_oracle(const std::string& path, std::uint64_t offset, std::size_t length) {
  uv_fs_t request{};
  int flags = O_RDONLY;
#ifdef O_NOFOLLOW
  flags |= O_NOFOLLOW;
#endif
#ifdef O_NONBLOCK
  flags |= O_NONBLOCK;
#endif
#ifdef O_BINARY
  flags |= O_BINARY;
#endif
  const int descriptor = uv_fs_open(nullptr, &request, path.c_str(), flags, 0, nullptr);
  uv_fs_req_cleanup(&request);
  if(descriptor < 0) return {{}, descriptor};
  struct Close {
    int descriptor;
    int consume() noexcept {
      if(descriptor < 0) return 0;
      uv_fs_t request{};
      const int code = uv_fs_close(nullptr, &request, std::exchange(descriptor, -1), nullptr);
      uv_fs_req_cleanup(&request);
      return code;
    }
    ~Close() { (void)consume(); }
  } close{descriptor};
  int error = uv_fs_fstat(nullptr, &request, descriptor, nullptr);
#ifdef _WIN32
  const bool regular = (request.statbuf.st_mode & _S_IFMT) == _S_IFREG;
#else
  const bool regular = S_ISREG(request.statbuf.st_mode);
#endif
  uv_fs_req_cleanup(&request);
  if(error < 0 || !regular) return {{}, error < 0 ? error : UV_EINVAL};
  std::string bytes(length, '\0');
  std::size_t used = 0;
  while(used < length) {
    auto buffer = uv_buf_init(bytes.data() + used, static_cast<unsigned>(length - used));
    const auto count = uv_fs_read(nullptr, &request, descriptor, &buffer, 1, static_cast<std::int64_t>(offset + used), nullptr);
    uv_fs_req_cleanup(&request);
    if(count == UV_EINTR) continue;
    if(count <= 0) return {{}, count < 0 ? static_cast<int>(count) : UV_EIO};
    used += static_cast<std::size_t>(count);
  }
  const int close_error = close.consume();
  return {close_error ? std::string{} : std::move(bytes), close_error};
}
}
