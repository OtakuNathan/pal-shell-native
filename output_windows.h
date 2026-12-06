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
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <bcrypt.h>
#include <filesystem>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <string>
#include <stdexcept>

namespace portal::pal_shell {
class OutputFiles {
  using Stage = ::pal::shell::io::OutputCreateStage;
  using Failure = ::pal::shell::io::OutputCreateFailure;
  std::filesystem::path directory_, stdout_native_, stderr_native_;
  bool owns_directory_ = false, owns_stdout_ = false, owns_stderr_ = false;
  using ReleaseStage = ::pal::shell::io::OutputReleaseStage;
  using ReleaseResult = ::pal::shell::io::OutputReleaseResult;
  ReleaseResult close_failure_;
  // Independent file positions: an inline observation must never seek the
  // descriptor that a child or capture owner is writing.
  int out_read_ = -1, err_read_ = -1;
  OutputFiles() = default;

  static std::string utf8_bytes(std::filesystem::path path) {
    const auto bytes = path.u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
  }
  ReleaseResult cleanup() noexcept {
    auto close_one = [this](int fd, ReleaseStage stage) noexcept {
      if(fd >= 0 && _close(fd) != 0 && !close_failure_)
        close_failure_ = ::pal::shell::io::OutputReleaseFailure{stage, std::error_code(errno, std::generic_category())};
    };
    close_one(std::exchange(out_read_, -1), ReleaseStage::stdout_reader_close);
    close_one(std::exchange(err_read_, -1), ReleaseStage::stderr_reader_close);
    close_one(std::exchange(out, -1), ReleaseStage::stdout_close);
    close_one(std::exchange(err, -1), ReleaseStage::stderr_close);
    auto missing = [](DWORD code) noexcept { return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND; };
    if(owns_stdout_) {
      if(!DeleteFileW(stdout_native_.c_str())) {
        auto code = GetLastError();
        if(!missing(code))
          return ::pal::shell::io::OutputReleaseFailure{ReleaseStage::stdout_unlink, std::error_code(static_cast<int>(code), std::system_category())};
      }
      owns_stdout_ = false;
    }
    if(owns_stderr_) {
      if(!DeleteFileW(stderr_native_.c_str())) {
        auto code = GetLastError();
        if(!missing(code))
          return ::pal::shell::io::OutputReleaseFailure{ReleaseStage::stderr_unlink, std::error_code(static_cast<int>(code), std::system_category())};
      }
      owns_stderr_ = false;
    }
    if(owns_directory_) {
      if(!RemoveDirectoryW(directory_.c_str())) {
        auto code = GetLastError();
        if(!missing(code))
          return ::pal::shell::io::OutputReleaseFailure{ReleaseStage::directory, std::error_code(static_cast<int>(code), std::system_category())};
      }
      owns_directory_ = false;
    }
    return close_failure_;
  }

public:
  using CreateResult = std::variant<std::unique_ptr<OutputFiles>, Failure>;
  int out = -1, err = -1;
  std::string stdout_path, stderr_path;
  [[nodiscard]] static CreateResult create(std::string, bool inline_read) {
    std::unique_ptr<OutputFiles> owner(new(std::nothrow) OutputFiles);
    if(!owner) return ::pal::shell::io::output_errno(Stage::allocation, ENOMEM);
    unsigned char random[16];
    const auto random_error = BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if(random_error) return Failure{Stage::identity, {}, static_cast<std::uint32_t>(random_error)};
    std::string name = "pal-native-shell-";
    for(auto c : random) {
      name += "0123456789abcdef"[c >> 4];
      name += "0123456789abcdef"[c & 15];
    }
    std::error_code error;
    auto base = std::filesystem::temp_directory_path(error);
    if(error) return Failure{Stage::temp_path, error};
    owner->directory_ = base / name;
    owner->stdout_native_ = owner->directory_ / "stdout";
    owner->stderr_native_ = owner->directory_ / "stderr";
    if(!std::filesystem::create_directory(owner->directory_, error)) return Failure{error ? Stage::directory : Stage::directory_exists, error};
    owner->owns_directory_ = true;
    owner->stdout_path = utf8_bytes(owner->stdout_native_);
    owner->stderr_path = utf8_bytes(owner->stderr_native_);
    owner->out = _wopen(owner->stdout_native_.c_str(), _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
    if(owner->out < 0) return ::pal::shell::io::output_errno(Stage::stdout_file, errno);
    owner->owns_stdout_ = true;
    owner->err = _wopen(owner->stderr_native_.c_str(), _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
    if(owner->err < 0) return ::pal::shell::io::output_errno(Stage::stderr_file, errno);
    owner->owns_stderr_ = true;
    if(inline_read) {
      owner->out_read_ = _wopen(owner->stdout_native_.c_str(), _O_RDONLY | _O_BINARY | _O_NOINHERIT, 0);
      if(owner->out_read_ < 0) return ::pal::shell::io::output_errno(Stage::stdout_reader, errno);
      owner->err_read_ = _wopen(owner->stderr_native_.c_str(), _O_RDONLY | _O_BINARY | _O_NOINHERIT, 0);
      if(owner->err_read_ < 0) return ::pal::shell::io::output_errno(Stage::stderr_reader, errno);
    }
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
    const int descriptor = error ? err_read_ : out_read_;
    if(length && descriptor < 0) return {{}, EBADF};
    return ::pal::shell::io::read_output(descriptor, length);
  }
  [[nodiscard]] ::pal::shell::io::InlineDuplicate duplicate_reader(bool error) const noexcept {
    // The single notification pump serializes these readers. Their shared
    // read position never aliases the independent capture/writer handle.
    return ::pal::shell::io::duplicate_inline_descriptor(error ? err_read_ : out_read_);
  }
  [[nodiscard]] ::pal::shell::io::OutputWriteReceipt append(std::span<const char> bytes, bool error = false) noexcept {
    return ::pal::shell::io::append_output(error ? err : out, bytes);
  }
};
}
