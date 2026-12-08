#pragma once
#include "native/bindings/observation_ledger.hpp"
#include "portal/backends/python.h"
#include <optional>
namespace portal::observation_snapshot_py {
namespace domain = ::pal::shell::domain;
inline std::optional<domain::ObservationScalar> scalar(PyObject* value) {
  domain::ObservationScalar result{};
  if(!value) return PyErr_Occurred() ? std::nullopt : std::optional<domain::ObservationScalar>(std::move(result));
  if(value == Py_None) {
    result.value = nullptr;
    return result;
  }
  if(PyBool_Check(value)) {
    result.value = std::int64_t(value == Py_True);
    return result;
  }
  if(PyLong_CheckExact(value)) {
    int overflow = 0;
    auto number = PyLong_AsLongLongAndOverflow(value, &overflow);
    if(!overflow && !PyErr_Occurred()) {
      result.value = static_cast<std::int64_t>(number);
      return result;
    }
    if(overflow > 0) {
      PyErr_Clear();
      auto unsigned_number = PyLong_AsUnsignedLongLong(value);
      if(!PyErr_Occurred()) {
        result.value = static_cast<std::uint64_t>(unsigned_number);
        return result;
      }
    }
    if(!PyErr_Occurred()) PyErr_SetString(PyExc_OverflowError, "observation scalar exceeds native integer range");
    return std::nullopt;
  }
  if(PyUnicode_CheckExact(value)) {
    Py_ssize_t size = 0;
    auto* text = PyUnicode_AsUTF8AndSize(value, &size);
    if(!text) return std::nullopt;
    result.value = std::string(text, static_cast<std::size_t>(size));
    return result;
  }
  PyErr_SetString(PyExc_TypeError, "observation metadata must contain scalar fields");
  return std::nullopt;
}
inline std::optional<std::uint64_t> counter(PyObject* raw, char const* key) {
  auto* value = PyDict_GetItemString(raw, key);
  if(!value) return PyErr_Occurred() ? std::nullopt : std::optional<std::uint64_t>(0);
  if(!PyLong_CheckExact(value)) {
    PyErr_Format(PyExc_TypeError, "%s must be an integer counter", key);
    return std::nullopt;
  }
  auto number = PyLong_AsUnsignedLongLong(value);
  if(PyErr_Occurred()) return std::nullopt;
  return static_cast<std::uint64_t>(number);
}
inline std::optional<domain::ObservationSnapshotInput> read(PyObject* raw) {
  if(!PyDict_CheckExact(raw)) {
    PyErr_SetString(PyExc_TypeError, "observation snapshot must be a dict");
    return std::nullopt;
  }
  domain::ObservationSnapshotInput result{};
  for(std::size_t i = 0; i < result.fields.size(); ++i) {
    auto field = scalar(PyDict_GetItemString(raw, domain::observation_field_names[i]));
    if(!field) return std::nullopt;
    result.fields[i] = std::move(*field);
  }
  auto* status = std::get_if<std::string>(&result.fields[static_cast<std::size_t>(domain::ObservationField::status)].value);
  if(!status) {
    PyErr_SetString(PyExc_TypeError, "observation status must be present text");
    return std::nullopt;
  }
  auto watch = counter(raw, "watch_generation");
  auto sequence = watch ? counter(raw, "event_sequence") : std::nullopt;
  auto out = sequence ? counter(raw, "stdout_total") : std::nullopt;
  auto err = out ? counter(raw, "stderr_total") : std::nullopt;
  if(!err) return std::nullopt;
  auto process = ::pal::shell::contract::parse_process_status(*status);
  const bool terminal = process && ::pal::shell::contract::terminal(*process);
  const bool deadline = result.fields[static_cast<std::size_t>(domain::ObservationField::deadline)].truth() && !terminal;
  const bool has_wake = result.fields[static_cast<std::size_t>(domain::ObservationField::wake)].truth();
  std::uint64_t elapsed = 0, remaining = 0, wake = 0;
  if(deadline || has_wake) {
    auto parsed = counter(raw, "elapsed_ms");
    if(!parsed) return std::nullopt;
    elapsed = *parsed;
  }
  if(deadline) {
    auto parsed = counter(raw, "remaining_ms");
    if(!parsed) return std::nullopt;
    remaining = *parsed;
  }
  if(has_wake) {
    auto parsed = counter(raw, "wake_remaining_ms");
    if(!parsed) return std::nullopt;
    wake = *parsed;
  }
  result.order = {::pal::shell::contract::WatchGeneration{*watch},
                  ::pal::shell::contract::EventSequence{*sequence},
                  {::pal::shell::contract::ByteCursor{*out}, ::pal::shell::contract::ByteCursor{*err}},
                  terminal};
  result.elapsed = ::pal::shell::contract::Duration{elapsed};
  result.remaining = ::pal::shell::contract::Duration{remaining};
  result.wake_remaining = ::pal::shell::contract::Duration{wake};
  return result;
}
}
namespace portal {
template <> struct py_backend::converter<pal_shell::ObservationInput> {
  static optional<pal_shell::ObservationInput> from(context_t&, PyObject* raw) {
    auto result = observation_snapshot_py::read(raw);
    if(!result) return {};
    return optional<pal_shell::ObservationInput>(std::move(*result));
  }
};
}
