#pragma once
#include "native/bindings/observation_snapshot.hpp"
namespace portal {
template <> struct py_backend::converter<pal_shell::PendingInput> {
  static optional<pal_shell::PendingInput> from(context_t&, PyObject* raw) {
    if(!PyDict_CheckExact(raw)) {
      PyErr_SetString(PyExc_TypeError, "pending output must be a dict");
      return {};
    }
    pal_shell::PendingInput result;
    if(!observation_snapshot_py::counter(raw, "session_id", result.session) || !observation_snapshot_py::counter(raw, "target", result.target) ||
       !observation_snapshot_py::counter(raw, "stdout_total", result.out) || !observation_snapshot_py::counter(raw, "stderr_total", result.err) ||
       !observation_snapshot_py::counter(raw, "event_sequence", result.sequence))
      return {};
    for(auto [name, field] : {std::pair{"runtime_epoch", &result.epoch}, std::pair{"output_id", &result.output}}) {
      auto* value = PyDict_GetItemString(raw, name);
      if(value && !observation_snapshot_py::scalar(value, *field)) return {};
    }
    if(auto* epoch = PyDict_GetItemString(raw, "runtime_epoch")) {
      // Match the existing observation scope's scalar string representation.
      auto* text = PyObject_Str(epoch);
      if(!text) return {};
      Py_ssize_t size = 0;
      auto* data = PyUnicode_AsUTF8AndSize(text, &size);
      if(data) result.coverage_epoch.assign(data, static_cast<std::size_t>(size));
      Py_DECREF(text);
      if(!data) return {};
    }
    auto* status = PyDict_GetItemString(raw, "status");
    if(!status || !PyUnicode_CheckExact(status)) {
      PyErr_SetString(PyExc_TypeError, "pending status must be text");
      return {};
    }
    Py_ssize_t status_size = 0;
    auto* text = PyUnicode_AsUTF8AndSize(status, &status_size);
    if(!text) return {};
    auto process = ::pal::shell::contract::parse_process_status(std::string_view(text, static_cast<std::size_t>(status_size)));
    result.terminal = process && ::pal::shell::contract::terminal(*process);
    return optional<pal_shell::PendingInput>(std::move(result));
  }
};
}
