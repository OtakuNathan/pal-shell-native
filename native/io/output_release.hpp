#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <system_error>
namespace pal::shell::io {
enum class OutputReleaseStage : std::uint8_t { stdout_close, stderr_close, stdout_reader_close, stderr_reader_close, stdout_unlink, stderr_unlink, directory };
struct OutputReleaseFailure {
  OutputReleaseStage stage;
  std::error_code error;
  [[nodiscard]] std::string diagnostic() const {
    const char* where = "directory";
    switch(stage) {
    case OutputReleaseStage::stdout_close:
      where = "stdout close";
      break;
    case OutputReleaseStage::stderr_close:
      where = "stderr close";
      break;
    case OutputReleaseStage::stdout_reader_close:
      where = "stdout reader close";
      break;
    case OutputReleaseStage::stderr_reader_close:
      where = "stderr reader close";
      break;
    case OutputReleaseStage::stdout_unlink:
      where = "stdout unlink";
      break;
    case OutputReleaseStage::stderr_unlink:
      where = "stderr unlink";
      break;
    case OutputReleaseStage::directory:
      break;
    }
    return std::string("output cleanup failed (") + where + "): " + error.message();
  }
};
using OutputReleaseResult = std::optional<OutputReleaseFailure>;
}
