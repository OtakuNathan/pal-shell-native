#pragma once
#include "python/pal_shell_worker/_file_core/native/detail/blocking_replies.hpp"
#include "portal/backends/python.h"
namespace portal::pal_shell {
struct LifecycleValue {
  py_backend::object_ref value;
};
struct LifecycleResult {
  bool error = false;
  LifecycleValue value;
};
// Cold synchronous lifecycle callers may wait; the callback owner never does.
// The existing stamped reply infrastructure transfers CPython owning ABI values.
class LifecycleReply final {
  using Replies = ::pal::native_v1::detail::BlockingReplies<1, 64>;
  Replies replies_{1};
  std::optional<Replies::Ticket> ticket_ = replies_.try_reserve();
  std::atomic<bool> completed_{false};
  bool taken_ = false;

public:
  explicit LifecycleReply(bool) {}
  ~LifecycleReply() {
    if(!ticket_ || taken_) return;
    if(completed_.load(std::memory_order_acquire)) {
      auto result = replies_.take<LifecycleResult>(*ticket_);
    } else replies_.refuse(*ticket_);
  }
  bool ready() const noexcept { return ticket_.has_value(); }
  int complete(bool error, LifecycleValue value) noexcept {
    if(!value.value.get() || (error && !PyExceptionInstance_Check(value.value.get()))) return 1;
    if(!ticket_ || completed_.exchange(true, std::memory_order_acq_rel)) return 7;
    replies_.complete(*ticket_, LifecycleResult{error, std::move(value)});
    return 0;
  }
  LifecycleResult take() {
    if(!ticket_ || taken_) throw std::runtime_error("lifecycle receipt is unavailable");
    auto* saved = PyEval_SaveThread();
    auto result = replies_.take<LifecycleResult>(*ticket_);
    PyEval_RestoreThread(saved);
    taken_ = true;
    return result;
  }
};
}
namespace portal {
template <> struct py_backend::converter<pal_shell::LifecycleValue> {
  static optional<pal_shell::LifecycleValue> from(context_t&, PyObject* value) {
    return optional<pal_shell::LifecycleValue>(pal_shell::LifecycleValue{object_ref(value, ref_policy::borrowed)});
  }
};
template <> struct py_backend::converter<pal_shell::LifecycleResult> {
  static PyObject* to(context_t&, pal_shell::LifecycleResult&& result) {
    if(result.error) {
      PyErr_SetObject(reinterpret_cast<PyObject*>(Py_TYPE(result.value.value.get())), result.value.value.get());
      return nullptr;
    }
    return result.value.value.release();
  }
};
}
