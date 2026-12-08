#pragma once
#include "native/bindings/observation_snapshot.hpp"
namespace portal::session_policy_py {
namespace service = ::pal::shell::service;
inline std::optional<service::SessionValue> value(PyObject* object, bool offsets) {
  using K = service::SessionValue::Kind;
  service::SessionValue result{};
  if(offsets) {
    if(!PyDict_CheckExact(object)) {
      PyErr_SetString(PyExc_TypeError, "output offsets must be a dict");
      return std::nullopt;
    }
    result.kind = K::offsets;
    PyObject *key, *entry;
    Py_ssize_t position = 0;
    while(PyDict_Next(object, &position, &key, &entry)) {
      if(!PyUnicode_CheckExact(key) || (PyUnicode_CompareWithASCIIString(key, "stdout") != 0 && PyUnicode_CompareWithASCIIString(key, "stderr") != 0)) {
        PyErr_SetString(PyExc_TypeError, "output offsets may contain only stdout and stderr");
        return std::nullopt;
      }
    }
    result.stdout_present = PyDict_GetItemString(object, "stdout") != nullptr;
    result.stderr_present = PyDict_GetItemString(object, "stderr") != nullptr;
    auto out = observation_snapshot_py::counter(object, "stdout");
    auto err = out ? observation_snapshot_py::counter(object, "stderr") : std::nullopt;
    if(!err) return std::nullopt;
    result.number = *out;
    result.stderr_bytes = *err;
    return result;
  }
  if(object == Py_None) {
    result.kind = K::null;
    return result;
  }
  if(PyBool_Check(object)) {
    result.kind = K::boolean;
    result.number = object == Py_True;
    return result;
  }
  if(PyLong_CheckExact(object)) {
    result.kind = K::number;
    result.number = PyLong_AsUnsignedLongLong(object);
    if(PyErr_Occurred()) return std::nullopt;
    return result;
  }
  if(PyUnicode_CheckExact(object)) {
    Py_ssize_t size = 0;
    auto* text = PyUnicode_AsUTF8AndSize(object, &size);
    if(!text) return std::nullopt;
    if(size > static_cast<Py_ssize_t>(result.text.size())) {
      PyErr_SetString(PyExc_ValueError, "session status is too long");
      return std::nullopt;
    }
    result.kind = K::text;
    result.size = static_cast<std::size_t>(size);
    if(size) std::memcpy(result.text.data(), text, result.size);
    return result;
  }
  PyErr_SetString(PyExc_TypeError, "invalid session policy field");
  return std::nullopt;
}
inline PyObject* to(service::SessionValue const& input) {
  using K = service::SessionValue::Kind;
  switch(input.kind) {
  case K::missing:
  case K::null:
    return Py_NewRef(Py_None);
  case K::boolean:
    return PyBool_FromLong(input.number != 0);
  case K::number:
    return PyLong_FromUnsignedLongLong(input.number);
  case K::text:
    return PyUnicode_DecodeUTF8(input.text.data(), input.size, "strict");
  case K::offsets: {
    auto* result = PyDict_New();
    if(!result) return nullptr;
    for(auto [key, present, count] : {std::tuple{"stdout", input.stdout_present, input.number}, std::tuple{"stderr", input.stderr_present, input.stderr_bytes}})
      if(present) {
        auto* number = PyLong_FromUnsignedLongLong(count);
        if(!number || PyDict_SetItemString(result, key, number)) {
          Py_XDECREF(number);
          Py_DECREF(result);
          return nullptr;
        }
        Py_DECREF(number);
      }
    return result;
  }
  }
  PyErr_SetString(PyExc_RuntimeError, "invalid native session value kind");
  return nullptr;
}
inline int register_fields(PyObject* module) {
  auto* result = PyTuple_New(service::session_field_names.size());
  if(!result) return -1;
  for(std::size_t i = 0; i < service::session_field_names.size(); ++i) {
    auto* field = PyUnicode_FromString(service::session_field_names[i]);
    if(!field) {
      Py_DECREF(result);
      return -1;
    }
    PyTuple_SET_ITEM(result, i, field);
  }
  if(PyModule_AddObject(module, "SESSION_POLICY_FIELDS", result)) {
    Py_DECREF(result);
    return -1;
  }
  return 0;
}
}
namespace portal {
template <> struct py_backend::converter<pal_shell::SessionPatch> {
  static optional<pal_shell::SessionPatch> from(context_t&, PyObject* raw) {
    if(!PyDict_CheckExact(raw)) return {};
    pal_shell::SessionPatch result;
    for(std::size_t i = 0; i < result.values.size(); ++i) {
      auto* field = PyDict_GetItemString(raw, ::pal::shell::service::session_field_names[i]);
      if(field) {
        result.present[i] = true;
        auto parsed = session_policy_py::value(field, i == static_cast<std::size_t>(::pal::shell::service::SessionField::offsets));
        if(!parsed) return {};
        result.values[i] = std::move(*parsed);
      }
    }
    return optional<pal_shell::SessionPatch>(std::move(result));
  }
};
template <> struct py_backend::converter<pal_shell::SessionRead> {
  static PyObject* to(context_t&, pal_shell::SessionRead const& result) {
    auto* value = session_policy_py::to(result.value);
    if(!value) return nullptr;
    auto* reply = Py_BuildValue("(iO)", static_cast<int>(result.receipt.code), value);
    Py_DECREF(value);
    return reply;
  }
};
}
