#pragma once
#ifndef _WIN32
#include "native/service/local_host_client.hpp"
#include "portal/backends/python.h"
#include <cstdint>
#include <limits>
#include <string>

namespace portal::pal_shell {
using LocalHostCommand = ::LocalCommand;
using LocalHostSubmitReply = ::pal::shell::service::local_host_client::SubmitReply;
using LocalHostDrainReply = ::pal::shell::service::local_host_client::DrainReply;

struct LocalHostSubmitInput {
  LocalHostCommand command{};
  std::string error;
};

class LocalHostTransport final : public ::pal::shell::service::local_host_client::Service {
public:
  LocalHostTransport(int fd, std::uint64_t first, std::uint64_t end, std::string output_dir) : Service(fd, first, end, std::move(output_dir)) {}
  LocalHostSubmitReply submit(LocalHostSubmitInput input, bool cleanup) {
    if(!input.error.empty()) return {5, std::move(input.error)};
    return Service::submit(std::move(input.command), cleanup);
  }
  int inflight_size() const { return static_cast<int>(inflight_count()); }
  int awaiting_size() const { return static_cast<int>(awaiting_count()); }
};
} // namespace portal::pal_shell

namespace portal {
namespace local_host_py {
inline bool read_blob(PyObject* dict, char const* key, std::size_t limit, std::string* out, std::string* error) {
  auto* raw = PyDict_GetItemString(dict, key);
  if(!raw) return !PyErr_Occurred();
  PyObject* encoded = nullptr;
  const char* data = nullptr;
  Py_ssize_t size = 0;
  if(PyBytes_Check(raw)) {
    if(PyBytes_AsStringAndSize(raw, const_cast<char**>(&data), &size) < 0) return false;
  } else if(PyUnicode_Check(raw)) {
    encoded = PyUnicode_AsEncodedString(raw, "utf-8", "surrogateescape");
    if(!encoded) return false;
    if(PyBytes_AsStringAndSize(encoded, const_cast<char**>(&data), &size) < 0) {
      Py_DECREF(encoded);
      return false;
    }
  } else {
    *error = "local engine expected text or bytes";
    return true;
  }
  if(size < 0 || static_cast<std::size_t>(size) > limit) {
    Py_XDECREF(encoded);
    *error = "local engine payload field exceeds " + std::to_string(limit) + " bytes";
    return true;
  }
  out->assign(data, static_cast<std::size_t>(size));
  Py_XDECREF(encoded);
  return true;
}

inline bool read_u64(PyObject* dict, char const* key, std::uint64_t* out, std::string* error) {
  auto* raw = PyDict_GetItemString(dict, key);
  if(!raw) return !PyErr_Occurred();
  if(!PyLong_CheckExact(raw) || PyBool_Check(raw)) {
    *error = "local engine expected u64";
    return true;
  }
  auto value = PyLong_AsUnsignedLongLong(raw);
  if(PyErr_Occurred()) {
    PyErr_Clear();
    *error = "local engine u64 out of range";
    return true;
  }
  *out = static_cast<std::uint64_t>(value);
  return true;
}

inline bool read_i32(PyObject* dict, char const* key, std::int32_t* out, std::string* error) {
  auto* raw = PyDict_GetItemString(dict, key);
  if(!raw) return !PyErr_Occurred();
  if(!PyLong_CheckExact(raw) || PyBool_Check(raw)) {
    *error = "local engine expected i32";
    return true;
  }
  int overflow = 0;
  long long value = PyLong_AsLongLongAndOverflow(raw, &overflow);
  if(PyErr_Occurred() || overflow != 0 || value < std::numeric_limits<std::int32_t>::min() || value > std::numeric_limits<std::int32_t>::max()) {
    PyErr_Clear();
    *error = "local engine i32 out of range";
    return true;
  }
  *out = static_cast<std::int32_t>(value);
  return true;
}

inline bool read_bool(PyObject* dict, char const* key, bool* out, std::string* error) {
  auto* raw = PyDict_GetItemString(dict, key);
  if(!raw) return !PyErr_Occurred();
  if(!PyBool_Check(raw)) {
    *error = "local engine expected boolean";
    return true;
  }
  *out = raw == Py_True;
  return true;
}

inline bool set_item(PyObject* dict, char const* key, PyObject* value) {
  if(!value) return false;
  const int rc = PyDict_SetItemString(dict, key, value);
  Py_DECREF(value);
  return rc == 0;
}

inline PyObject* utf8_replace(std::string const& value) { return PyUnicode_DecodeUTF8(value.data(), static_cast<Py_ssize_t>(value.size()), "replace"); }

inline PyObject* event_to_dict(::pal::shell::service::local_host_client::ReceivedEvent const& item) {
  py_backend::object_ref dict(PyDict_New(), py_backend::ref_policy::owned);
  if(!dict) return nullptr;
  if(item.rejection) {
    if(!set_item(dict.get(), "request_id", PyLong_FromUnsignedLongLong(item.request_id)) ||
       !set_item(dict.get(), "session_id", PyLong_FromUnsignedLongLong(0)) || !set_item(dict.get(), "status", PyUnicode_FromString("rejected")) ||
       !set_item(dict.get(), "error", utf8_replace(item.error))) {
      return nullptr;
    }
    return dict.release();
  }
  auto const& ev = item.event;
  auto opt_u64 = [](bool present, std::uint64_t val) -> PyObject* {
    if(!present) {
      Py_INCREF(Py_None);
      return Py_None;
    }
    return PyLong_FromUnsignedLongLong(val);
  };
  auto opt_i32 = [](bool present, std::int32_t val) -> PyObject* {
    if(!present) {
      Py_INCREF(Py_None);
      return Py_None;
    }
    return PyLong_FromLong(val);
  };
  if(!set_item(dict.get(), "request_id", PyLong_FromUnsignedLongLong(ev.request)) ||
     !set_item(dict.get(), "session_id", PyLong_FromUnsignedLongLong(ev.session)) ||
     !set_item(dict.get(), "output_id", PyLong_FromUnsignedLongLong(ev.output)) || !set_item(dict.get(), "event_kind", utf8_replace(ev.event_kind)) ||
     !set_item(dict.get(), "event_sequence", PyLong_FromUnsignedLongLong(ev.event_sequence)) ||
     !set_item(dict.get(), "watch_generation", PyLong_FromUnsignedLongLong(ev.watch_generation)) ||
     !set_item(dict.get(), "elapsed_ms", PyLong_FromUnsignedLongLong(ev.elapsed_ms)) ||
     !set_item(dict.get(), "remaining_ms", opt_u64(ev.has_deadline, ev.remaining_ms)) ||
     !set_item(dict.get(), "wake_remaining_ms", opt_u64(ev.has_wake, ev.wake_remaining_ms)) ||
     !set_item(dict.get(), "watching", PyBool_FromLong(ev.watching)) || !set_item(dict.get(), "has_deadline", PyBool_FromLong(ev.has_deadline)) ||
     !set_item(dict.get(), "has_wake", PyBool_FromLong(ev.has_wake)) || !set_item(dict.get(), "status", utf8_replace(ev.status)) ||
     !set_item(dict.get(), "error", utf8_replace(ev.error)) ||
     !set_item(dict.get(), "stdout_path", PyUnicode_DecodeFSDefaultAndSize(ev.stdout_path.data(), static_cast<Py_ssize_t>(ev.stdout_path.size()))) ||
     !set_item(dict.get(), "stderr_path", PyUnicode_DecodeFSDefaultAndSize(ev.stderr_path.data(), static_cast<Py_ssize_t>(ev.stderr_path.size()))) ||
     !set_item(dict.get(), "stdout_total", PyLong_FromUnsignedLongLong(ev.stdout_total)) ||
     !set_item(dict.get(), "stderr_total", PyLong_FromUnsignedLongLong(ev.stderr_total)) ||
     !set_item(dict.get(), "returncode", opt_i32(ev.has_returncode, ev.returncode)) || !set_item(dict.get(), "signal", PyLong_FromLong(ev.signal)) ||
     !set_item(dict.get(), "has_returncode", PyBool_FromLong(ev.has_returncode)) || !set_item(dict.get(), "tty", PyBool_FromLong(ev.tty)) ||
     !set_item(dict.get(), "truncated", PyBool_FromLong(ev.truncated))) {
    return nullptr;
  }
  return dict.release();
}
} // namespace local_host_py

template <> struct py_backend::converter<pal_shell::LocalHostSubmitInput> {
  static optional<pal_shell::LocalHostSubmitInput> from(context_t&, PyObject* object) {
    if(!PyDict_CheckExact(object)) {
      PyErr_SetString(PyExc_TypeError, "local command must be an owning dict");
      return {};
    }
    pal_shell::LocalHostSubmitInput input{};
    auto& cmd = input.command;
    using namespace local_host_py;
    auto step = [&](bool ok) -> bool { return ok && input.error.empty(); };
    bool ok = true;
    if(step(ok)) ok = read_u64(object, "request", &cmd.request, &input.error);
    if(step(ok)) ok = read_blob(object, "operation", 32, &cmd.operation, &input.error);
    if(step(ok)) ok = read_u64(object, "session", &cmd.session, &input.error);
    if(step(ok)) ok = read_blob(object, "shell", 4096, &cmd.shell, &input.error);
    if(step(ok)) ok = read_blob(object, "text", 262144, &cmd.text, &input.error);
    if(step(ok)) ok = read_blob(object, "cwd", 4096, &cmd.cwd, &input.error);
    if(step(ok)) ok = read_blob(object, "stdin", 524288, &cmd.stdin, &input.error);
    if(step(ok)) ok = read_bool(object, "has_stdin", &cmd.has_stdin, &input.error);
    if(step(ok)) ok = read_bool(object, "tty", &cmd.tty, &input.error);
    if(step(ok)) ok = read_bool(object, "authorized", &cmd.authorized, &input.error);
    if(step(ok)) ok = read_i32(object, "wait", &cmd.wait, &input.error);
    if(step(ok)) ok = read_i32(object, "timeout", &cmd.timeout, &input.error);
    if(step(ok)) ok = read_i32(object, "rows", &cmd.rows, &input.error);
    if(step(ok)) ok = read_i32(object, "columns", &cmd.columns, &input.error);
    if(step(ok)) ok = read_bool(object, "terminal", &cmd.terminal, &input.error);
    if(step(ok)) ok = read_blob(object, "approval", 64, &cmd.approval, &input.error);
    if(step(ok)) ok = read_blob(object, "epoch", 64, &cmd.epoch, &input.error);
    if(!ok) return {};
    return optional<pal_shell::LocalHostSubmitInput>(std::move(input));
  }
};

template <> struct py_backend::converter<pal_shell::LocalHostSubmitReply> {
  static PyObject* to(context_t&, pal_shell::LocalHostSubmitReply const& value) {
    py_backend::object_ref text(local_host_py::utf8_replace(value.diagnostic), py_backend::ref_policy::owned);
    if(!text) return nullptr;
    return Py_BuildValue("(iO)", value.code, text.get());
  }
};

template <> struct py_backend::converter<pal_shell::LocalHostDrainReply> {
  static PyObject* to(context_t&, pal_shell::LocalHostDrainReply const& value) {
    py_backend::object_ref list(PyList_New(static_cast<Py_ssize_t>(value.events.size())), py_backend::ref_policy::owned);
    if(!list) return nullptr;
    for(std::size_t i = 0; i < value.events.size(); ++i) {
      auto* item = local_host_py::event_to_dict(value.events[i]);
      if(!item) return nullptr;
      PyList_SET_ITEM(list.get(), static_cast<Py_ssize_t>(i), item);
    }
    py_backend::object_ref err(local_host_py::utf8_replace(value.lost_error), py_backend::ref_policy::owned);
    if(!err) return nullptr;
    return Py_BuildValue("(iOOO)", value.code, value.lost ? Py_True : Py_False, err.get(), list.get());
  }
};
} // namespace portal
#endif
