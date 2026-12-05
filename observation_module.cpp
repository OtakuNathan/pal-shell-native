// Passive host snapshot projection. No engine, transport or dispatch dependency.
#include <Python.h>
#include "native/domain/observation_facts.hpp"
#include <array>
#include <memory>

namespace {
using namespace pal::shell;
struct PyRelease {
  void operator()(PyObject* value) const noexcept { Py_XDECREF(value); }
};
using PyOwned = std::unique_ptr<PyObject, PyRelease>;

enum Key : std::size_t {
  session_id,
  target,
  status,
  returncode,
  signal,
  error,
  watching,
  has_deadline,
  has_wake,
  truncated,
  observation_error,
  elapsed_ms,
  remaining_ms,
  wake_remaining_ms,
  deadline_expired,
  deadline_elapsed_ms,
  wake_due,
  wake_elapsed_ms,
  key_count
};
constexpr std::array key_names{"session_id",
                               "target",
                               "status",
                               "returncode",
                               "signal",
                               "error",
                               "watching",
                               "has_deadline",
                               "has_wake",
                               "truncated",
                               "observation_error",
                               "elapsed_ms",
                               "remaining_ms",
                               "wake_remaining_ms",
                               "deadline_expired",
                               "deadline_elapsed_ms",
                               "wake_due",
                               "wake_elapsed_ms"};
static_assert(key_names.size() == key_count);
// Per-module Python-owned keys; no process-global Python-object lifetime.
struct KeyState {
  PyObject* keys[key_count];
};
KeyState* key_state(PyObject* module) noexcept { return static_cast<KeyState*>(PyModule_GetState(module)); }
PyObject* lookup(PyObject* snapshot, KeyState* state, Key key) noexcept { return PyDict_GetItemWithError(snapshot, state->keys[key]); }

bool flag(PyObject* snapshot, KeyState* state, Key name, bool* value) noexcept {
  auto* raw = lookup(snapshot, state, name);
  if(!raw && PyErr_Occurred()) return false;
  auto truth = raw ? PyObject_IsTrue(raw) : 0;
  if(truth < 0) return false;
  *value = truth != 0;
  return true;
}

bool duration(PyObject* snapshot, KeyState* state, Key name, contract::Duration* value) noexcept {
  auto* raw = lookup(snapshot, state, name);
  if(!raw) {
    if(PyErr_Occurred()) return false;
    *value = contract::Duration{};
    return true;
  }
  if(!PyLong_CheckExact(raw)) {
    PyErr_Format(PyExc_TypeError, "%s must be an integer duration", key_names[name]);
    return false;
  }
  auto count = PyLong_AsUnsignedLongLong(raw);
  if(PyErr_Occurred()) return false;
  *value = contract::Duration{count};
  return true;
}

bool add_clock(PyObject* state, PyObject* raw, KeyState* keys, bool visible, Key present_name, Key remaining_name, Key due_name, Key scheduled_name) noexcept {
  bool present = false;
  if(!flag(raw, keys, present_name, &present)) return false;
  if(!present || !visible) return true;
  contract::Duration remaining, elapsed;
  if(!duration(raw, keys, remaining_name, &remaining) || (remaining.present() && !duration(raw, keys, elapsed_ms, &elapsed))) return false;
  auto result = domain::semantic_clock({present, visible, elapsed, remaining});
  if(!result) {
    PyErr_SetString(PyExc_OverflowError, "semantic observation clock overflow");
    return false;
  }
  switch(result->state) {
  case domain::ClockState::hidden:
    return true;
  case domain::ClockState::due:
    return PyDict_SetItem(state, keys->keys[due_name], Py_True) == 0;
  case domain::ClockState::scheduled: {
    PyOwned value(PyLong_FromUnsignedLongLong(result->elapsed_deadline.value()));
    return value && PyDict_SetItem(state, keys->keys[scheduled_name], value.get()) == 0;
  }
  }
  PyErr_SetString(PyExc_RuntimeError, "invalid semantic observation clock");
  return false;
}

PyObject* semantic_state(PyObject* module, PyObject* raw) noexcept {
  if(!PyDict_CheckExact(raw)) {
    PyErr_SetString(PyExc_TypeError, "observation snapshot must be a dict");
    return nullptr;
  }
  auto* keys = key_state(module);
  PyOwned state(PyDict_New());
  if(!state) return nullptr;
  // Presence is part of the legacy projection: missing and explicit null
  // remain distinct. No output body or operational metadata is retained.
  for(std::size_t key = session_id; key <= observation_error; ++key) {
    auto* value = lookup(raw, keys, static_cast<Key>(key));
    if(!value && PyErr_Occurred()) return nullptr;
    if(value && PyDict_SetItem(state.get(), keys->keys[key], value) != 0) return nullptr;
  }
  bool terminal = false;
  if(auto* value = lookup(raw, keys, status)) {
    if(!PyUnicode_CheckExact(value)) {
      PyErr_SetString(PyExc_TypeError, "observation status must be a string");
      return nullptr;
    }
    Py_ssize_t length = 0;
    auto* text = PyUnicode_AsUTF8AndSize(value, &length);
    if(!text) return nullptr;
    if(auto parsed = contract::parse_process_status(std::string_view{text, static_cast<std::size_t>(length)})) terminal = contract::terminal(*parsed);
  } else if(PyErr_Occurred()) return nullptr;
  if(!add_clock(state.get(), raw, keys, !terminal, has_deadline, remaining_ms, deadline_expired, deadline_elapsed_ms) ||
     !add_clock(state.get(), raw, keys, true, has_wake, wake_remaining_ms, wake_due, wake_elapsed_ms))
    return nullptr;
  return state.release();
}

int traverse(PyObject* module, visitproc visit, void* arg) noexcept {
  auto* state = key_state(module);
  if(state)
    for(auto* key : state->keys) { Py_VISIT(key); }
  return 0;
}
int clear(PyObject* module) noexcept {
  auto* state = key_state(module);
  if(state)
    for(auto& key : state->keys) { Py_CLEAR(key); }
  return 0;
}
void free_module(void* module) noexcept { clear(static_cast<PyObject*>(module)); }
int initialize(PyObject* module) noexcept {
  auto* state = key_state(module);
  if(!state) return -1;
  for(std::size_t i = 0; i < key_count; ++i) {
    if(!state->keys[i]) state->keys[i] = PyUnicode_InternFromString(key_names[i]);
    if(!state->keys[i]) return -1;
  }
  return 0;
}
PyMethodDef methods[] = {{"semantic_state", semantic_state, METH_O, "Project passive observation facts."}, {nullptr, nullptr, 0, nullptr}};
PyModuleDef_Slot slots[] = {{Py_mod_exec, reinterpret_cast<void*>(initialize)}, {0, nullptr}};
PyModuleDef definition = {
    PyModuleDef_HEAD_INIT, "_pal_shell_observation", "Passive observation metadata.", sizeof(KeyState), methods, slots, traverse, clear, free_module};
}
PyMODINIT_FUNC PyInit__pal_shell_observation() { return PyModuleDef_Init(&definition); }
