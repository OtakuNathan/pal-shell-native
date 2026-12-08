#pragma once
#include "native/contract/auth_wire.hpp"
#include "native/contract/service_wire.hpp"
#include "native/bindings/python_refs.hpp"
#include <Python.h>
#include <stdexcept>

namespace shell_service_py {
using Owned = pal::shell::python::Owned;
namespace wire = pal::shell::contract::wire_projection;
namespace auth = pal::shell::contract::auth_wire;
namespace rpc = portal::typed_rpc;
namespace w = portal::wire;
struct InputError : std::invalid_argument {
  std::string code;
  InputError(std::string code, std::string reason) : std::invalid_argument(std::move(reason)), code(std::move(code)) {}
};
inline PyObject* input_error(PyObject* module, std::string const& code, char const* reason) {
  PyErr_Clear();
  Owned type(PyObject_GetAttrString(module, "InputError"));
  if(!type) return nullptr;
  Owned value(PyObject_CallFunction(type.get(), "s", reason));
  Owned tag(PyUnicode_FromString(code.c_str()));
  if(!value || !tag || PyObject_SetAttrString(value.get(), "code", tag.get())) return nullptr;
  PyErr_SetObject(type.get(), value.get());
  return nullptr;
}
inline PyObject* field(PyObject* object, char const* key) { return PyDict_GetItemString(object, key); }
inline std::string text(PyObject* object, char const* key, std::string fallback = {}) {
  auto* value = field(object, key);
  if(!value || value == Py_None) return fallback;
  if(!PyUnicode_Check(value)) throw InputError(std::string_view(key) == "stdin" ? "invalid_stdin" : "invalid_request", std::string(key) + " must be text");
  Py_ssize_t size = 0;
  const char* data = PyUnicode_AsUTF8AndSize(value, &size);
  if(!data) throw std::invalid_argument("Invalid UTF-8 request text");
  return std::string(data, size);
}
inline std::uint64_t integer(PyObject* object, char const* key, std::uint64_t fallback = 0, std::uint64_t maximum = (1ull << 63) - 1) {
  auto* value = field(object, key);
  if(!value || value == Py_None) return fallback;
  if(!PyLong_CheckExact(value)) throw std::invalid_argument(std::string(key) + " must be an integer");
  const auto number = PyLong_AsUnsignedLongLong(value);
  if(PyErr_Occurred() || number > maximum) {
    PyErr_Clear();
    throw std::invalid_argument(std::string(key) + " is out of range");
  }
  return number;
}
inline bool boolean(PyObject* object, char const* key, bool fallback = false) {
  auto* value = field(object, key);
  if(!value) return fallback;
  if(!PyBool_Check(value)) throw std::invalid_argument(std::string(key) + " must be boolean");
  return value == Py_True;
}
inline void keys(PyObject* object, std::initializer_list<std::string_view> allowed) {
  Py_ssize_t pos = 0;
  PyObject *key, *value;
  while(PyDict_Next(object, &pos, &key, &value)) {
    if(!PyUnicode_Check(key)) throw std::invalid_argument("Request keys must be text");
    const char* name = PyUnicode_AsUTF8(key);
    if(!name) throw std::invalid_argument("Invalid request key");
    if(std::string_view(name) == "runtime_epoch") continue;
    if(std::find(allowed.begin(), allowed.end(), name) == allowed.end()) throw std::invalid_argument("Unsupported Shell argument");
  }
}
inline void put(PyObject* dict, char const* key, PyObject* value) {
  Owned owned(value);
  if(!owned || PyDict_SetItemString(dict, key, owned.get())) throw std::runtime_error("Cannot publish Shell value");
}
inline PyObject* string(std::string_view value) { return PyUnicode_DecodeUTF8(value.data(), value.size(), "replace"); }
inline PyObject* failure(wire::FailureWire const& value) {
  const auto extent = value.extent;
  const char* effect = extent == 0 ? "not_started" : extent == 1 ? "not_applied" : extent == 2 ? "applied" : "unknown";
  return Py_BuildValue("{s:s,s:s,s:s}", "code", value.code.c_str(), "message", value.diagnostic.c_str(), "effect", effect);
}
inline PyObject* snapshot(wire::SnapshotWire const& value) {
  Owned result(PyDict_New());
  if(!result) return nullptr;
  auto const status = pal::shell::contract::process_state_name(static_cast<pal::shell::contract::ProcessState>(value.state));
  put(result.get(), "runtime_epoch", string(value.identity.epoch));
  put(result.get(), "session_id", PyLong_FromUnsignedLongLong(value.session_id));
  put(result.get(), "output_id", string(value.output_token));
  put(result.get(), "snapshot", string(value.proof));
  put(result.get(), "execution_id", string(value.execution));
  put(result.get(), "status", string(status));
  put(result.get(), "event_kind", string(value.event_kind));
  put(result.get(), "event_sequence", PyLong_FromUnsignedLongLong(value.sequence));
  put(result.get(), "watch_generation", PyLong_FromUnsignedLongLong(value.watch));
  put(result.get(), "stdout_total", PyLong_FromUnsignedLongLong(value.stdout_bytes));
  put(result.get(), "stderr_total", PyLong_FromUnsignedLongLong(value.stderr_bytes));
  put(result.get(), "elapsed_ms", PyLong_FromUnsignedLongLong(value.elapsed_ms));
  put(result.get(), "remaining_ms", value.has_deadline ? PyLong_FromUnsignedLongLong(value.remaining_ms) : Py_NewRef(Py_None));
  put(result.get(), "wake_remaining_ms", value.has_wake ? PyLong_FromUnsignedLongLong(value.wake_remaining_ms) : Py_NewRef(Py_None));
  put(result.get(), "returncode", value.exit_status.present ? PyLong_FromLong(value.exit_status.value) : Py_NewRef(Py_None));
  put(result.get(), "signal", PyLong_FromLong(value.signal));
  put(result.get(), "has_returncode", PyBool_FromLong(value.exit_status.present));
  put(result.get(), "has_deadline", PyBool_FromLong(value.has_deadline));
  put(result.get(), "has_wake", PyBool_FromLong(value.has_wake));
  put(result.get(), "watching", PyBool_FromLong(value.watching));
  put(result.get(), "tty", PyBool_FromLong(value.tty));
  put(result.get(), "truncated", PyBool_FromLong(value.truncated));
  put(result.get(), "output_complete", PyBool_FromLong(!value.truncated));
  put(result.get(), "error", string(value.error));
  if(!value.observation_error.empty()) put(result.get(), "observation_error", string(value.observation_error));
  return result.release();
}
inline PyObject* present(wire::QueryWire value) {
  if(value.failure.present &&
     (value.failure.value.code == "execution_unknown" || value.failure.value.code == "runtime_changed" || value.failure.value.code == "operation_conflict" ||
      value.failure.value.code == "operation_capacity" || value.failure.value.code == "invalid_request" || value.failure.value.code == "invalid_stdin" ||
      value.failure.value.code == "stdin_pty_conflict" || value.failure.value.code == "stdin_unsupported" || value.failure.value.code == "invalid_session"))
    return Py_BuildValue("{s:O,s:N}", "ok", Py_False, "error", failure(value.failure.value));
  Owned result(Py_BuildValue("{s:s,s:s,s:O,s:O}", "operation_id", value.identity.operation.c_str(), "state",
                             value.state == 0   ? "pending"
                             : value.state == 1 ? "complete"
                                                : "failed",
                             "result", Py_None, "error", Py_None));
  if(!result) return nullptr;
  if(value.snapshot.present) put(result.get(), "result", snapshot(value.snapshot.value));
  if(value.control.present) {
    Owned payload(value.snapshot.present ? snapshot(value.snapshot.value) : PyDict_New());
    if(!payload) return nullptr;
    const char* names[] = {"input_accepted", "released",         "output_released", "acknowledged",
                           "wait_cancelled", "cancel_requested", "write_acquired",  "write_released"};
    const auto kind = value.control.value.kind;
    if(kind != static_cast<unsigned>(wire::ControlReceiptKind::acknowledged) || !value.snapshot.present)
      put(payload.get(), "status", PyUnicode_FromString(kind < std::size(names) ? names[kind] : "acknowledged"));
    put(result.get(), "result", payload.release());
  }
  if(value.failure.present) put(result.get(), "error", failure(value.failure.value));
  return Py_BuildValue("{s:O,s:N}", "ok", Py_True, "result", result.release());
}
inline PyObject* present(wire::ObservationWire value) {
  if(value.failure.present) return Py_BuildValue("{s:O,s:N}", "ok", Py_False, "error", failure(value.failure.value));
  return Py_BuildValue("{s:O,s:N}", "ok", Py_True, "result", value.snapshot.present ? snapshot(value.snapshot.value) : PyDict_New());
}
inline PyObject* present(wire::ReceiptWire value) {
  if(value.failure.present) return Py_BuildValue("{s:O,s:N}", "ok", Py_False, "error", failure(value.failure.value));
  return Py_BuildValue("{s:O,s:{s:s}}", "ok", Py_True, "result", "status", "output_released");
}
inline PyObject* present(wire::OutputReadReplyWire value) {
  if(value.failure.present) return Py_BuildValue("{s:O,s:N}", "ok", Py_False, "error", failure(value.failure.value));
  if(!value.chunk.present) throw std::runtime_error("Missing native output chunk");
  auto const& chunk = value.chunk.value;
  return Py_BuildValue("{s:O,s:{s:y#,s:K,s:K}}", "ok", Py_True, "result", "data", chunk.bytes.data(), static_cast<Py_ssize_t>(chunk.bytes.size()), "offset",
                       static_cast<unsigned long long>(chunk.offset), "total", static_cast<unsigned long long>(chunk.total));
}
inline PyObject* present(wire::EventBatchWire value) {
  if(value.failure.present) return Py_BuildValue("{s:O,s:N}", "ok", Py_False, "error", failure(value.failure.value));
  Owned events(PyList_New(value.observations.size()));
  if(!events) return nullptr;
  Py_ssize_t index = 0;
  for(auto const& item : value.observations) {
    auto* row = Py_BuildValue("{s:K,s:N}", "cursor", static_cast<unsigned long long>(item.event_cursor), "result", snapshot(item));
    if(!row) return nullptr;
    PyList_SET_ITEM(events.get(), index++, row);
  }
  return Py_BuildValue("{s:O,s:{s:K,s:N}}", "ok", Py_True, "result", "cursor", static_cast<unsigned long long>(value.cursor), "events", events.release());
}
template <class Method, class Input> PyObject* prepare(char const* name, Input value) {
  rpc::prepared_request<Method> request(w::limits{}, std::move(value));
  if(request.error() != rpc::errc::ok) throw std::invalid_argument("Shell request exceeds typed contract limits");
  rpc::bytes bytes(request.size());
  w::writer writer(bytes.data(), bytes.size());
  if(request.write(writer) != rpc::errc::ok) throw std::invalid_argument("Invalid typed Shell request");
  return Py_BuildValue("(sy#)", name, bytes.data(), static_cast<Py_ssize_t>(bytes.size()));
}
template <class Method> PyObject* parse(char const* data, Py_ssize_t size) {
  auto result = rpc::decode_response<Method>(w::view{reinterpret_cast<std::uint8_t const*>(data), static_cast<std::size_t>(size)}, w::limits{});
  if(!result) throw std::runtime_error("Mismatched native Shell response schema");
  return present(std::move(result.value));
}
inline PyObject* prepare(PyObject* module, PyObject* args) {
  const char* method;
  PyObject* input;
  if(!PyArg_ParseTuple(args, "sO!", &method, &PyDict_Type, &input)) return nullptr;
  try {
    const std::string name(method), epoch = text(input, "runtime_epoch"), operation = text(input, "operation_id");
    if(name == "submit") {
      keys(input, {"operation_id", "cmd", "cwd", "stdin", "tty", "wait_ms", "timeout_ms"});
      wire::SubmitWire value{{epoch, operation}, text(input, "cmd"), text(input, "cwd"), {}, boolean(input, "tty"), 0, {}};
      value.wait_ms = integer(input, "wait_ms", value.tty ? 1000 : 300000, 300000);
      if(auto* raw = field(input, "stdin"); raw && raw != Py_None) value.stdin_text = {true, text(input, "stdin")};
      if(auto* raw = field(input, "timeout_ms"); raw && raw != Py_None)
        value.timeout_ms = {true, static_cast<std::uint32_t>(integer(input, "timeout_ms", 0, 86400000))};
      return prepare<wire::Submit>("submit", std::move(value));
    }
    if(name == "query") {
      keys(input, {"operation_id", "wait_ms"});
      return prepare<wire::Query>("query", wire::OperationWire{epoch, operation, static_cast<std::uint32_t>(integer(input, "wait_ms", 0, 300000))});
    }
    if(name == "observe") {
      keys(input, {"session_id"});
      return prepare<wire::Observe>("observe", wire::SessionWire{epoch, integer(input, "session_id")});
    }
    if(name == "events") {
      keys(input, {"after", "wait_ms"});
      return prepare<wire::ReadEvents>(
          "events", wire::EventCursorWire{epoch, integer(input, "after", 0), static_cast<std::uint32_t>(integer(input, "wait_ms", 30000, 30000))});
    }
    if(name == "release") return prepare<wire::ReleaseOutput>("release", wire::OutputWire{epoch, {}, {true, text(input, "output_id")}});
    if(name == "read" || name == "output") {
      keys(input, {"output_id", "snapshot", "stream", "offset", "length"});
      auto stream = text(input, "stream", "stdout");
      if(stream != "stdout" && stream != "stderr") throw std::invalid_argument("Invalid output stream");
      if(integer(input, "length", 262144, 262144) == 0) throw std::invalid_argument("Output length must be positive");
      return prepare<wire::ReadOutput>("read", wire::ReadOutputWire{{epoch, {}, {true, text(input, "output_id")}},
                                                                    static_cast<std::uint8_t>(text(input, "stream", "stdout") == "stderr"),
                                                                    integer(input, "offset"),
                                                                    static_cast<std::uint32_t>(integer(input, "length", 262144, 262144)),
                                                                    text(input, "snapshot")});
    }
    if(name == "session") {
      const auto action = text(input, "action", "read");
      if(action == "read") keys(input, {"operation_id", "session_id", "action", "wait_ms"});
      else if(action == "watch") keys(input, {"operation_id", "session_id", "action", "wait_ms", "extend_by_ms"});
      else if(action == "extend") keys(input, {"operation_id", "session_id", "action", "extend_by_ms"});
      else if(action == "write") keys(input, {"operation_id", "session_id", "action", "text"});
      else if(action == "resize") keys(input, {"operation_id", "session_id", "action", "rows", "columns"});
      else keys(input, {"operation_id", "session_id", "action"});
      const wire::SessionControlWire control{{epoch, operation}, {epoch, integer(input, "session_id")}};
      if(action == "read")
        return prepare<wire::ReadSession>("read_session",
                                          wire::ReadSessionWire{control.session, static_cast<std::uint32_t>(integer(input, "wait_ms", 0, 300000)), operation});
      if(action == "watch")
        return prepare<wire::Watch>("watch", wire::WatchWire{control, static_cast<std::uint32_t>(integer(input, "wait_ms", 0, 300000)),
                                                             static_cast<std::uint32_t>(integer(input, "extend_by_ms", 0, 2147483647))});
      if(action == "extend")
        return prepare<wire::Extend>("extend", wire::ExtendWire{control, static_cast<std::uint32_t>(integer(input, "extend_by_ms", 0, 2147483647))});
      if(action == "write") return prepare<wire::WriteInput>("write", wire::InputWire{control, text(input, "text")});
      if(action == "resize")
        return prepare<wire::Resize>("resize", wire::ResizeWire{control, static_cast<std::uint16_t>(integer(input, "rows", 0, 65535)),
                                                                static_cast<std::uint16_t>(integer(input, "columns", 0, 65535))});
      if(action == "terminate") return prepare<wire::Terminate>("terminate", control);
      if(action == "release") return prepare<wire::ReleaseSession>("release_session", control);
      if(action == "unwatch") return prepare<wire::Unwatch>("unwatch", control);
    }
    throw std::invalid_argument("Unknown ordinary Shell method");
  } catch(InputError const& error) { return input_error(module, error.code, error.what()); } catch(std::exception const& error) {
    return input_error(module, "invalid_request", error.what());
  }
}
inline PyObject* parse(PyObject*, PyObject* args) {
  const char *method, *data;
  Py_ssize_t size;
  if(!PyArg_ParseTuple(args, "sy#", &method, &data, &size)) return nullptr;
  try {
    const std::string name(method);
    if(name == "submit") return parse<wire::Submit>(data, size);
    if(name == "query") return parse<wire::Query>(data, size);
    if(name == "observe") return parse<wire::Observe>(data, size);
    if(name == "events") return parse<wire::ReadEvents>(data, size);
    if(name == "read_session") return parse<wire::ReadSession>(data, size);
    if(name == "release") return parse<wire::ReleaseOutput>(data, size);
    if(name == "read") return parse<wire::ReadOutput>(data, size);
    if(name == "watch") return parse<wire::Watch>(data, size);
    if(name == "extend") return parse<wire::Extend>(data, size);
    if(name == "write") return parse<wire::WriteInput>(data, size);
    if(name == "resize") return parse<wire::Resize>(data, size);
    if(name == "terminate") return parse<wire::Terminate>(data, size);
    if(name == "release_session") return parse<wire::ReleaseSession>(data, size);
    if(name == "unwatch") return parse<wire::Unwatch>(data, size);
    throw std::invalid_argument("Unknown Shell response method");
  } catch(std::exception const& error) {
    if(!PyErr_Occurred()) PyErr_SetString(PyExc_RuntimeError, error.what());
    return nullptr;
  }
}
inline PyObject* prepare_grant(PyObject*, PyObject* args) {
  const char *method, *data;
  Py_ssize_t size;
  if(!PyArg_ParseTuple(args, "sy#", &method, &data, &size)) return nullptr;
  try {
    return prepare<auth::ConsumeGrant>("grant", auth::BoundaryWire{method, std::string(data, size)});
  } catch(std::exception const& error) {
    if(!PyErr_Occurred()) PyErr_SetString(PyExc_ValueError, error.what());
    return nullptr;
  }
}
inline PyObject* parse_grant(PyObject*, PyObject* value) {
  char* data;
  Py_ssize_t size;
  if(PyBytes_AsStringAndSize(value, &data, &size) < 0) return nullptr;
  auto result = rpc::decode_response<auth::ConsumeGrant>(w::view{reinterpret_cast<std::uint8_t const*>(data), static_cast<std::size_t>(size)}, w::limits{});
  if(!result || result.value.failure.present) {
    PyErr_SetString(PyExc_RuntimeError, "Single-use grant receipt was not confirmed");
    return nullptr;
  }
  return PyBytes_FromStringAndSize(result.value.payload.data(), result.value.payload.size());
}
inline PyObject* prepare_boundary(PyObject*, PyObject* args) {
  const char *method, *data;
  Py_ssize_t size;
  if(!PyArg_ParseTuple(args, "sy#", &method, &data, &size)) return nullptr;
  try {
    return prepare<auth::BoundaryCall>("boundary", auth::BoundaryWire{method, std::string(data, size)});
  } catch(std::exception const& error) {
    if(!PyErr_Occurred()) PyErr_SetString(PyExc_ValueError, error.what());
    return nullptr;
  }
}
inline PyObject* parse_boundary(PyObject*, PyObject* value) {
  char* data;
  Py_ssize_t size;
  if(PyBytes_AsStringAndSize(value, &data, &size) < 0) return nullptr;
  auto result = rpc::decode_response<auth::BoundaryCall>(w::view{reinterpret_cast<std::uint8_t const*>(data), static_cast<std::size_t>(size)}, w::limits{});
  if(!result || result.value.failure.present) {
    PyErr_SetString(PyExc_RuntimeError, "Native file/helper boundary unavailable or mismatched");
    return nullptr;
  }
  return PyBytes_FromStringAndSize(result.value.payload.data(), result.value.payload.size());
}
inline PyObject* proof_token(PyObject*, PyObject* value) {
  if(!PyUnicode_Check(value)) Py_RETURN_NONE;
  const char* text = PyUnicode_AsUTF8(value);
  if(!text) return nullptr;
  namespace crypto = pal::shell::service::common_worker::crypto;
  auto decoded = crypto::base64url_decode(text);
  if(!decoded || decoded->size() < 34) Py_RETURN_NONE;
  std::string_view raw(decoded->data() + 32, decoded->size() - 32);
  // Routing hint only. The selected native/file authority verifies the MAC.
  if(raw.front() != '[') Py_RETURN_NONE;
  auto parsed = crypto::parse_json_string(raw, 1);
  if(!parsed) Py_RETURN_NONE;
  return string(parsed->value);
}
}
