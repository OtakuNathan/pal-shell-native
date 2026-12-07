#pragma once
#include "file_io_awaitable.hpp"
namespace pal::shell::service::output_cache {
namespace backend = ::pal::native_v1::execution::file_backend;
namespace files = ::pal::native_v1::execution::file_commit;
namespace buffer = ::pal::native_v1::execution::file_buffer;
namespace cancellation = ::pal::native_v1::execution::file_cancellation;
using IoPhase = ::pal::native_v1::execution::file_io::Phase;
using Buffer = buffer::Buffer;
using Id = std::uint64_t;
enum class Mode { create, write, read, remove };
#ifdef PAL_SHELL_OUTPUT_CACHE_TEST_DRIVER
inline void (*before_physical_io)(Mode) noexcept = nullptr;
#endif
struct IoRequest {
  Mode mode;
  std::string path;
  Id offset = 0, length = 0;
  Buffer data;
};
struct IoResult {
  int error = 0;
  Id written = 0;
  bool created = false, removed = false;
  Buffer data;
};
struct IoState {
  IoRequest request;
  IoResult result;
  IoPhase phase;
  explicit IoState(IoRequest value) noexcept : request(std::move(value)) {}
};
// Reuse the shared Pal FF awaitable and libuv work/after-work handoff. These
// synchronous filesystem calls run exclusively on its physical I/O worker.
struct IoOperation {
  using State = IoState;
  using Request = IoRequest;
  using Result = IoResult;
  static auto prepare(Request request) noexcept { return std::unique_ptr<State>(new(std::nothrow) State(std::move(request))); }
  static void queue(State& state) noexcept { files::require(state.phase.template dispatch<IoPhase::Event::Queue>()); }
  static void perform(State& state) noexcept {
    files::require(state.phase.template dispatch<IoPhase::Event::Start>());
    auto& r = state.request;
#ifdef PAL_SHELL_OUTPUT_CACHE_TEST_DRIVER
    if(before_physical_io) before_physical_io(r.mode);
#endif
    auto& result = state.result;
    if(r.path.empty() || r.path.find('\0') != std::string::npos || !files::native_path(r.path).is_absolute()) result.error = UV_EINVAL;
    else if(r.mode == Mode::remove) {
      auto code = files::fs([&](uv_fs_t* req) { return uv_fs_unlink(nullptr, req, r.path.c_str(), nullptr); });
      result.error = code == UV_ENOENT ? 0 : code;
      result.removed = result.error == 0;
    } else {
      int flags = r.mode == Mode::create ? O_CREAT | O_EXCL | O_WRONLY : r.mode == Mode::write ? O_WRONLY : O_RDONLY;
#ifdef O_NOFOLLOW
      flags |= O_NOFOLLOW;
#endif
#ifdef O_NONBLOCK
      flags |= O_NONBLOCK;
#endif
      auto code = files::fs([&](uv_fs_t* req) { return uv_fs_open(nullptr, req, r.path.c_str(), files::binary_flags(flags), 0600, nullptr); });
      if(code < 0) result.error = code;
      else {
        files::Descriptor descriptor(code);
        result.created = r.mode == Mode::create;
        uv_fs_t inspected{};
        auto checked = uv_fs_fstat(nullptr, &inspected, descriptor.value, nullptr);
        auto info = inspected.statbuf;
        uv_fs_req_cleanup(&inspected);
        if(checked < 0) result.error = checked;
        else if(!files::regular(info)) result.error = UV_EINVAL;
        else if(r.mode == Mode::write) {
          while(result.written < r.data.size) {
            auto bytes = uv_buf_init(r.data.bytes.get() + result.written, static_cast<unsigned>(r.data.size - result.written));
            auto count = files::fs([&](uv_fs_t* req) { return uv_fs_write(nullptr, req, descriptor.value, &bytes, 1, r.offset + result.written, nullptr); });
            if(count == UV_EINTR) continue;
            if(count <= 0) {
              result.error = count ? static_cast<int>(count) : UV_EIO;
              break;
            }
            result.written += static_cast<Id>(count);
          }
        } else if(r.mode == Mode::read) {
          std::array<char, 65536> bytes;
          while(result.data.size < r.length) {
            auto chunk = uv_buf_init(bytes.data(), static_cast<unsigned>(std::min<Id>(bytes.size(), r.length - result.data.size)));
            auto count = files::fs([&](uv_fs_t* req) { return uv_fs_read(nullptr, req, descriptor.value, &chunk, 1, r.offset + result.data.size, nullptr); });
            if(count == UV_EINTR) continue;
            if(count <= 0) {
              result.error = count ? static_cast<int>(count) : UV_EIO;
              break;
            }
            if(!result.data.append(bytes.data(), static_cast<std::size_t>(count))) {
              result.error = UV_ENOMEM;
              break;
            }
          }
        }
        if(auto closed = descriptor.close(); closed < 0 && !result.error) result.error = closed;
      }
    }
    files::require(state.phase.template dispatch<IoPhase::Event::Finish>());
  }
  static void allocation_failed(State& state) noexcept {
    state.result.error = UV_ENOMEM;
    if(state.phase.state() == IoPhase::State::Working) files::require(state.phase.template dispatch<IoPhase::Event::Finish>());
  }
  static void joined(State& state, int status) noexcept {
    if(state.phase.state() == IoPhase::State::Queued) {
      state.result.error = status ? status : UV_ECANCELED;
      files::require(state.phase.template dispatch<IoPhase::Event::Refuse>());
    } else if(status) state.result.error = status;
    files::require(state.phase.template dispatch<IoPhase::Event::Join>());
  }
  static void refused(State& state, int error) noexcept {
    state.result.error = error;
    files::require(state.phase.template dispatch<IoPhase::Event::Refuse>());
    files::require(state.phase.template dispatch<IoPhase::Event::Join>());
  }
  static void cancelled(State& state, cancellation::Kind) noexcept {
    if(!state.result.error) state.result.error = UV_ECANCELED;
    state.result.data = {}; // Keep physical create/write/remove facts through cancellation.
  }
  static Result cancelled_result(cancellation::Kind) noexcept {
    Result result;
    result.error = UV_ECANCELED;
    return result;
  }
  static Result consume(State& state) noexcept { return std::move(state.result); }
};
}
