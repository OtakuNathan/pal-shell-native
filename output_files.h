#pragma once
#include "native/io/output_write.hpp"
#include "native/io/output_read.hpp"
#include "native/io/output_create.hpp"
#include <memory>
#include <new>
#include <variant>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <system_error>
#include <sys/stat.h>
#include <unistd.h>

namespace portal::pal_shell {
// The manager owns these files until explicit result handoff/release or shutdown.
class OutputFiles {
  using Stage = ::pal::shell::io::OutputCreateStage;
  using Failure = ::pal::shell::io::OutputCreateFailure;
  std::string directory_;
  bool owns_directory_ = false;
  OutputFiles() = default;

  void cleanup() noexcept {
    // A failed O_EXCL is not authority to unlink the existing file.
    if(out >= 0) {
      ::close(out);
      ::unlink(stdout_path.c_str());
    }
    if(err >= 0) {
      ::close(err);
      ::unlink(stderr_path.c_str());
    }
    if(owns_directory_) ::rmdir(directory_.c_str());
  }

public:
  using CreateResult = std::variant<std::unique_ptr<OutputFiles>, Failure>;
  int out = -1, err = -1;
  std::string stdout_path, stderr_path;
  [[nodiscard]] static CreateResult create(std::string directory, bool) {
    std::unique_ptr<OutputFiles> owner(new(std::nothrow) OutputFiles);
    if(!owner) return ::pal::shell::io::output_errno(Stage::allocation, ENOMEM);
    const char* tmpdir = ::getenv("TMPDIR");
    owner->directory_ = (!directory.empty() ? std::move(directory) : std::string(tmpdir && *tmpdir ? tmpdir : "/tmp")) + "/pal-native-shell-output-XXXXXX";
    // mkdtemp mutates the already-owned buffer. There is no allocation gap
    // between successful directory creation and recording its owner.
    if(!mkdtemp(owner->directory_.data())) return ::pal::shell::io::output_errno(Stage::directory, errno);
    owner->owns_directory_ = true;
    owner->stdout_path = owner->directory_ + "/stdout";
    owner->stderr_path = owner->directory_ + "/stderr";
    owner->out = open(owner->stdout_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if(owner->out < 0) return ::pal::shell::io::output_errno(Stage::stdout_file, errno);
    owner->err = open(owner->stderr_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if(owner->err < 0) return ::pal::shell::io::output_errno(Stage::stderr_file, errno);
    return owner;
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
