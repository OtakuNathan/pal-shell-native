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
    auto session = observation_snapshot_py::counter(raw, "session_id");
    auto target = session ? observation_snapshot_py::counter(raw, "target") : std::nullopt;
    auto out = target ? observation_snapshot_py::counter(raw, "stdout_total") : std::nullopt;
    auto err = out ? observation_snapshot_py::counter(raw, "stderr_total") : std::nullopt;
    auto sequence = err ? observation_snapshot_py::counter(raw, "event_sequence") : std::nullopt;
    if(!sequence) return {};
    result.session = *session;
    result.target = *target;
    result.out = *out;
    result.err = *err;
    result.sequence = *sequence;
    if(auto* value = PyDict_GetItemString(raw, "runtime_epoch")) {
      auto parsed = observation_snapshot_py::scalar(value);
      if(!parsed) return {};
      result.epoch = std::move(*parsed);
    }
    if(auto* value = PyDict_GetItemString(raw, "output_id")) {
      auto parsed = observation_snapshot_py::scalar(value);
      if(!parsed) return {};
      result.output = std::move(*parsed);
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
