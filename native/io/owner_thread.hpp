#pragma once
#include <cstdlib>
#include <optional>
#include <string>
#include <uv.h>

namespace pal::shell::io {
struct ThreadStartFailure {
  int code;
  std::string diagnostic() const { return uv_strerror(code); }
};
// Physical resource owner, not a business state machine. Only its owning lane
// starts/joins it. The argument must outlive the callback and physical join.
class OwnerThread final {
  std::optional<uv_thread_t> handle_;
public:
  OwnerThread() = default;
  OwnerThread(const OwnerThread&) = delete;
  OwnerThread& operator=(const OwnerThread&) = delete;
  ~OwnerThread() { if(handle_) std::abort(); }
  [[nodiscard]] std::optional<ThreadStartFailure> start(uv_thread_cb entry, void* argument) noexcept {
    if(handle_) std::abort();
    handle_.emplace();
    const int code = uv_thread_create(&*handle_, entry, argument);
    if(code) { handle_.reset(); return ThreadStartFailure{code}; }
    return std::nullopt;
  }
  bool joinable() const noexcept { return handle_.has_value(); }
  void join() noexcept {
    if(!handle_ || uv_thread_join(&*handle_)) std::abort();
    handle_.reset();
  }
};
}
