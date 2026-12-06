#pragma once
#include "native/service/file_logical_lane.hpp"
#include <Python.h>
#include <stdexcept>
#include <string>
namespace portal::pal_shell {
namespace logical = ::pal::native_v1::execution::logical;
namespace file_registry = ::pal::native_v1::execution::file_registry;
namespace file_commit = ::pal::native_v1::execution::file_commit;
namespace file_io = ::pal::native_v1::execution::file_io;
namespace file_read = ::pal::native_v1::execution::file_read;
namespace file_mutation = ::pal::native_v1::execution::file_mutation;
namespace file_text = ::pal::native_v1::execution::file_text;
#ifndef _WIN32
namespace file_execution = ::pal::native_v1::execution::file_execution;
#endif
struct FileLogicalWithoutGil {
  PyThreadState* state = PyEval_SaveThread();
  FileLogicalWithoutGil() = default;
  FileLogicalWithoutGil(const FileLogicalWithoutGil&) = delete;
  ~FileLogicalWithoutGil() { PyEval_RestoreThread(state); }
};
class FileAuthority final {
  ::pal::shell::service::FileLogicalLane lane_;
  using LogicalWithoutGil = FileLogicalWithoutGil;

public:
  explicit FileAuthority(unsigned capacity) : lane_(capacity) {
    if(lane_.status() != logical::Code::ok) {
      const auto failure = lane_.init_failure();
      throw std::runtime_error("shared file authority initialization failed: stage=" + std::to_string(static_cast<int>(failure.stage)) +
                               " code=" + std::to_string(failure.code));
    }
  }
  int status() const noexcept { return static_cast<int>(lane_.status()); }
  ~FileAuthority() {
    LogicalWithoutGil unlock;
    (void)lane_.close();
  }
  int close() noexcept {
    LogicalWithoutGil unlock;
    return static_cast<int>(lane_.close());
  }
#include "live/execution_logical_methods.inc"
#include "live/execution_file_registry_methods.inc"
#ifndef _WIN32
#include "live/execution_file_async_methods.inc"
#endif
};
}
