#pragma once
#include "native/io/output_write.hpp"
#include "native/io/output_read.hpp"
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <system_error>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace portal::pal_shell {
// The manager owns these files until explicit result handoff/release or shutdown.
class OutputFiles {
  std::string directory_;
  void cleanup() noexcept {
    if(out >= 0) ::close(out);
    if(err >= 0) ::close(err);
    if(!stdout_path.empty()) ::unlink(stdout_path.c_str());
    if(!stderr_path.empty()) ::unlink(stderr_path.c_str());
    if(!directory_.empty()) ::rmdir(directory_.c_str());
  }

public:
  int out = -1, err = -1;
  std::string stdout_path, stderr_path;
  explicit OutputFiles(const std::string& directory = {}) {
    const char* tmpdir = ::getenv("TMPDIR");
    std::string base = !directory.empty() ? directory : (tmpdir && *tmpdir ? tmpdir : "/tmp");
    std::string pattern_str = base + "/pal-native-shell-output-XXXXXX";
    std::vector<char> pattern(pattern_str.begin(), pattern_str.end());
    pattern.push_back('\0');
    if(!mkdtemp(pattern.data())) throw std::system_error(errno, std::generic_category(), "output directory");
    try {
      directory_ = pattern.data();
      stdout_path = directory_ + "/stdout";
      stderr_path = directory_ + "/stderr";
      out = open(stdout_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
      if(out < 0) throw std::system_error(errno, std::generic_category(), "stdout file");
      err = open(stderr_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
      if(err < 0) throw std::system_error(errno, std::generic_category(), "stderr file");
    } catch(...) {
      cleanup();
      throw;
    }
  }
  ~OutputFiles() { cleanup(); }
  OutputFiles(const OutputFiles&) = delete;
  OutputFiles& operator=(const OutputFiles&) = delete;
  static std::uint64_t size(int fd) {
    struct stat status{};
    if(fstat(fd, &status)) throw std::system_error(errno, std::generic_category(), "output size");
    return static_cast<std::uint64_t>(status.st_size);
  }
  [[nodiscard]] ::pal::shell::io::OutputReadReceipt read(bool error, std::uint64_t length) const {
    return ::pal::shell::io::read_output(error ? err : out, length);
  }
  [[nodiscard]] ::pal::shell::io::OutputWriteReceipt append(std::span<const char> bytes, bool error = false) noexcept {
    return ::pal::shell::io::append_output(error ? err : out, bytes);
  }
};
}
