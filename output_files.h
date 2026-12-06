#pragma once
#include "native/io/output_write.hpp"
#include "native/io/output_read.hpp"
#include "native/io/output_size.hpp"
#include "native/io/output_create.hpp"
#include "native/io/output_release.hpp"
#include "native/io/inline_sources.hpp"
#include <utility>
#include <cstdio>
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
  bool owns_directory_ = false, owns_stdout_ = false, owns_stderr_ = false;
  using ReleaseStage = ::pal::shell::io::OutputReleaseStage;
  using ReleaseResult = ::pal::shell::io::OutputReleaseResult;
  ReleaseResult close_failure_;
  OutputFiles() = default;

  ReleaseResult cleanup() noexcept {
    // Close ownership is consumed exactly once. Never retry a numeric fd
    // after a failed close: its reuse/closure may be uncertain.
    auto close_one = [this](int fd, ReleaseStage stage) noexcept {
      if(fd >= 0 && ::close(fd) != 0 && !close_failure_)
        close_failure_ = ::pal::shell::io::OutputReleaseFailure{stage, std::error_code(errno, std::generic_category())};
    };
    close_one(std::exchange(out, -1), ReleaseStage::stdout_close);
    close_one(std::exchange(err, -1), ReleaseStage::stderr_close);
    // A failed O_EXCL is not authority to unlink an existing entry.
    if(owns_stdout_) {
      if(::unlink(stdout_path.c_str()) != 0 && errno != ENOENT)
        return ::pal::shell::io::OutputReleaseFailure{ReleaseStage::stdout_unlink, std::error_code(errno, std::generic_category())};
      owns_stdout_ = false;
    }
    if(owns_stderr_) {
      if(::unlink(stderr_path.c_str()) != 0 && errno != ENOENT)
        return ::pal::shell::io::OutputReleaseFailure{ReleaseStage::stderr_unlink, std::error_code(errno, std::generic_category())};
      owns_stderr_ = false;
    }
    if(owns_directory_) {
      if(::rmdir(directory_.c_str()) != 0 && errno != ENOENT)
        return ::pal::shell::io::OutputReleaseFailure{ReleaseStage::directory, std::error_code(errno, std::generic_category())};
      owns_directory_ = false;
    }
    return close_failure_;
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
    owner->owns_stdout_ = true;
    owner->err = open(owner->stderr_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if(owner->err < 0) return ::pal::shell::io::output_errno(Stage::stderr_file, errno);
    owner->owns_stderr_ = true;
    return owner;
  }
  [[nodiscard]] ReleaseResult release() noexcept { return cleanup(); }
  ~OutputFiles() {
    if(auto failure = cleanup())
      std::fprintf(stderr, "shell output cleanup unconfirmed: stage=%u code=%d\n", static_cast<unsigned>(failure->stage), failure->error.value());
  }
  OutputFiles(const OutputFiles&) = delete;
  OutputFiles& operator=(const OutputFiles&) = delete;
  [[nodiscard]] static ::pal::shell::io::OutputSizeResult size(int fd) noexcept { return ::pal::shell::io::size_output(fd); }
  [[nodiscard]] ::pal::shell::io::OutputReadReceipt read(bool error, std::uint64_t length) const {
    return ::pal::shell::io::read_output(error ? err : out, length);
  }
  [[nodiscard]] ::pal::shell::io::InlineDuplicate duplicate_reader(bool error) const noexcept {
    return ::pal::shell::io::duplicate_inline_descriptor(error ? err : out);
  }
  [[nodiscard]] ::pal::shell::io::OutputWriteReceipt append(std::span<const char> bytes, bool error = false) noexcept {
    return ::pal::shell::io::append_output(error ? err : out, bytes);
  }
};
}
