#pragma once
#include <cstdint>
#include <string>
#include <system_error>

namespace pal::shell::io {
// Resource acquisition failures before the existing child-start boundary.
enum class OutputCreateStage : std::uint8_t {
  allocation,
  identity,
  temp_path,
  directory,
  directory_exists,
  stdout_file,
  stderr_file,
  stdout_reader,
  stderr_reader
};
struct OutputCreateFailure {
  OutputCreateStage stage;
  std::error_code error;
  std::uint32_t native_status = 0;
  [[nodiscard]] std::string diagnostic() const {
    const char* prefix = "output creation failed";
    switch(stage) {
    case OutputCreateStage::allocation:
      prefix = "output owner allocation failed";
      break;
    case OutputCreateStage::identity:
      prefix = "output identity generation failed";
      break;
    case OutputCreateStage::temp_path:
      prefix = "output temporary directory";
      break;
    case OutputCreateStage::directory:
      prefix = "output directory";
      break;
    case OutputCreateStage::directory_exists:
      prefix = "output directory exists";
      break;
    case OutputCreateStage::stdout_file:
#ifdef _WIN32
    case OutputCreateStage::stderr_file:
      prefix = "output file creation failed";
      break;
#else
      prefix = "stdout file";
      break;
    case OutputCreateStage::stderr_file:
      prefix = "stderr file";
      break;
#endif
    case OutputCreateStage::stdout_reader:
    case OutputCreateStage::stderr_reader:
      prefix = "output reader creation failed";
      break;
    }
    if(native_status) return std::string(prefix) + " (native status " + std::to_string(native_status) + ")";
    return error ? std::string(prefix) + ": " + error.message() : std::string(prefix);
  }
};
[[nodiscard]] inline OutputCreateFailure output_errno(OutputCreateStage stage, int code) noexcept {
  return {stage, std::error_code(code, std::generic_category())};
}
}
