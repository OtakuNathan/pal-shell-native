#pragma once
#include "native/io/output_write.hpp"
#include "native/io/output_read.hpp"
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
  std::filesystem::path directory_;
  // Independent file positions: an inline observation must never seek the
  // descriptor that a child or the capture owner is writing.
  int out_read_ = -1, err_read_ = -1;
  static std::string utf8_bytes(std::filesystem::path path) {
    const auto bytes = path.u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
  }

public:
  int out = -1, err = -1;
  std::string stdout_path, stderr_path;
  explicit OutputFiles(bool inline_read) {
    unsigned char random[16];
    if(BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG)) throw std::runtime_error("output identity generation failed");
    std::string name = "pal-native-shell-";
    for(auto c : random) {
      name += "0123456789abcdef"[c >> 4];
      name += "0123456789abcdef"[c & 15];
    }
    directory_ = std::filesystem::temp_directory_path() / name;
    if(!std::filesystem::create_directory(directory_)) throw std::runtime_error("output directory exists");
    try {
      stdout_path = utf8_bytes(directory_ / "stdout");
      stderr_path = utf8_bytes(directory_ / "stderr");
      out = _wopen((directory_ / "stdout").c_str(), _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
      err = _wopen((directory_ / "stderr").c_str(), _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
      if(out < 0 || err < 0) throw std::runtime_error("output file creation failed");
      if(inline_read) {
        out_read_ = _wopen((directory_ / "stdout").c_str(), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
        err_read_ = _wopen((directory_ / "stderr").c_str(), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
        if(out_read_ < 0 || err_read_ < 0) throw std::runtime_error("output reader creation failed");
      }
    } catch(...) {
      cleanup();
      throw;
    }
  }
  void cleanup() noexcept {
    if(out_read_ >= 0) _close(out_read_);
    if(err_read_ >= 0) _close(err_read_);
    if(out >= 0) _close(out);
    if(err >= 0) _close(err);
    std::error_code error;
    std::filesystem::remove_all(directory_, error);
  }
  ~OutputFiles() { cleanup(); }
  OutputFiles(const OutputFiles&) = delete;
  OutputFiles& operator=(const OutputFiles&) = delete;
  static std::uint64_t size(int fd) {
    auto n = _filelengthi64(fd);
    if(n < 0) throw std::runtime_error("output size failed");
    return n;
  }
  [[nodiscard]] ::pal::shell::io::OutputReadReceipt read(bool error, std::uint64_t length) const {
    const int descriptor = error ? err_read_ : out_read_;
    if(length && descriptor < 0) return {{}, EBADF};
    return ::pal::shell::io::read_output(descriptor, length);
  }
  [[nodiscard]] ::pal::shell::io::OutputWriteReceipt append(std::span<const char> bytes, bool error = false) noexcept {
    return ::pal::shell::io::append_output(error ? err : out, bytes);
  }
};
}
