#pragma once
#include "native/bindings/observation_ledger.hpp"
#include "portal/backends/python.h"
namespace portal::observation_snapshot_py {
namespace domain = ::pal::shell::domain;
inline bool scalar(PyObject* value, domain::ObservationScalar& result) {
  if(!value) return !PyErr_Occurred();
  if(value == Py_None) {
    result.value = nullptr;
    return true;
  }
  if(PyBool_Check(value)) {
    result.value = std::int64_t(value == Py_True);
    return true;
  }
  if(PyLong_CheckExact(value)) {
    int overflow = 0;
    auto number = PyLong_AsLongLongAndOverflow(value, &overflow);
    if(!overflow && !PyErr_Occurred()) {
      result.value = static_cast<std::int64_t>(number);
      return true;
    }
    if(overflow > 0) {
      PyErr_Clear();
      auto unsigned_number = PyLong_AsUnsignedLongLong(value);
      if(!PyErr_Occurred()) {
        result.value = static_cast<std::uint64_t>(unsigned_number);
        return true;
      }
    }
    if(!PyErr_Occurred()) PyErr_SetString(PyExc_OverflowError, "observation scalar exceeds native integer range");
    return false;
  }
  if(PyUnicode_CheckExact(value)) {
    Py_ssize_t size = 0;
    auto* text = PyUnicode_AsUTF8AndSize(value, &size);
    if(!text) return false;
    result.value = std::string(text, static_cast<std::size_t>(size));
    return true;
  }
  PyErr_SetString(PyExc_TypeError, "observation metadata must contain scalar fields");
  return false;
}
inline bool counter(PyObject* raw, char const* key, std::uint64_t& result) {
  auto* value = PyDict_GetItemString(raw, key);
  if(!value) {
    result = 0;
    return !PyErr_Occurred();
  }
  if(!PyLong_CheckExact(value)) {
    PyErr_Format(PyExc_TypeError, "%s must be an integer counter", key);
    return false;
  }
  result = PyLong_AsUnsignedLongLong(value);
  return !PyErr_Occurred();
}
inline bool read(PyObject* raw, domain::ObservationSnapshotInput& result) {
  if(!PyDict_CheckExact(raw)) {
    PyErr_SetString(PyExc_TypeError, "observation snapshot must be a dict");
    return false;
  }
  for(std::size_t i = 0; i < result.fields.size(); ++i)
    if(!scalar(PyDict_GetItemString(raw, domain::observation_field_names[i]), result.fields[i])) return false;
  auto* status = std::get_if<std::string>(&result.fields[static_cast<std::size_t>(domain::ObservationField::status)].value);
  if(!status) {
    PyErr_SetString(PyExc_TypeError, "observation status must be present text");
    return false;
  }
  std::uint64_t watch = 0, sequence = 0, out = 0, err = 0, elapsed = 0, remaining = 0, wake = 0;
  if(!counter(raw, "watch_generation", watch) || !counter(raw, "event_sequence", sequence) || !counter(raw, "stdout_total", out) ||
     !counter(raw, "stderr_total", err))
    return false;
  auto process = ::pal::shell::contract::parse_process_status(*status);
  const bool terminal = process && ::pal::shell::contract::terminal(*process);
  const bool deadline = result.fields[static_cast<std::size_t>(domain::ObservationField::deadline)].truth() && !terminal;
  const bool has_wake = result.fields[static_cast<std::size_t>(domain::ObservationField::wake)].truth();
  if((deadline || has_wake) && !counter(raw, "elapsed_ms", elapsed)) return false;
  if(deadline && !counter(raw, "remaining_ms", remaining)) return false;
  if(has_wake && !counter(raw, "wake_remaining_ms", wake)) return false;
  result.order = {::pal::shell::contract::WatchGeneration{watch},
                  ::pal::shell::contract::EventSequence{sequence},
                  {::pal::shell::contract::ByteCursor{out}, ::pal::shell::contract::ByteCursor{err}},
                  terminal};
  result.elapsed = ::pal::shell::contract::Duration{elapsed};
  result.remaining = ::pal::shell::contract::Duration{remaining};
  result.wake_remaining = ::pal::shell::contract::Duration{wake};
  return true;
}
}
namespace portal {
template <> struct py_backend::converter<pal_shell::ObservationInput> {
  static optional<pal_shell::ObservationInput> from(context_t&, PyObject* raw) {
    pal_shell::ObservationInput result;
    if(!observation_snapshot_py::read(raw, result)) return {};
    return optional<pal_shell::ObservationInput>(std::move(result));
  }
};
}
