#pragma once
#include "native/bindings/route_registry.hpp"
#include "native/bindings/observation_snapshot.hpp"
#include "portal/backends/python.h"
namespace portal::route_policy_py {
namespace domain = ::pal::shell::domain;
inline std::optional<std::string> read_text(PyObject* raw) {
  if(!raw || !PyUnicode_CheckExact(raw)) {
    PyErr_SetString(PyExc_TypeError, "route field must be owning text");
    return std::nullopt;
  }
  Py_ssize_t size = 0;
  auto* data = PyUnicode_AsUTF8AndSize(raw, &size);
  if(!data) return std::nullopt;
  return std::string(data, static_cast<std::size_t>(size));
}
inline PyObject* text(std::string const& value) { return PyUnicode_DecodeUTF8(value.data(), static_cast<Py_ssize_t>(value.size()), "strict"); }
inline int register_fields(PyObject* module) {
  py_backend::object_ref fields(PyTuple_New(domain::route_flag_names.size() + 3), py_backend::ref_policy::owned);
  if(!fields) return -1;
  std::size_t i = 0;
  for(auto name : domain::route_flag_names) {
    auto* item = PyUnicode_FromString(name);
    if(!item) return -1;
    PyTuple_SET_ITEM(fields.get(), i++, item);
  }
  for(auto name : {"latest_status", "target", "origin_turn"}) {
    auto* item = PyUnicode_FromString(name);
    if(!item) return -1;
    PyTuple_SET_ITEM(fields.get(), i++, item);
  }
  return PyModule_AddObjectRef(module, "ROUTE_POLICY_FIELDS", fields.get());
}
}
namespace portal {
template <> struct py_backend::converter<pal_shell::RoutePatch> {
  static optional<pal_shell::RoutePatch> from(context_t&, PyObject* raw) {
    if(!PyDict_CheckExact(raw)) {
      PyErr_SetString(PyExc_TypeError, "route policy must be an owning dict");
      return {};
    }
    pal_shell::RoutePatch result;
    using namespace route_policy_py;
    for(unsigned i = 0; i < domain::route_flag_names.size(); ++i) {
      auto* item = PyDict_GetItemString(raw, domain::route_flag_names[i]);
      if(!item) continue;
      if(!PyBool_Check(item)) {
        PyErr_SetString(PyExc_TypeError, "route policy flags must be booleans");
        return {};
      }
      result.present |= 1U << i;
      if(item == Py_True) result.flags |= 1U << i;
    }
    if(auto* item = PyDict_GetItemString(raw, "latest_status")) {
      result.status_present = true;
      if(item != Py_None) {
        auto status = read_text(item);
        if(!status) return {};
        result.status = std::move(*status);
      }
    }
    return optional<pal_shell::RoutePatch>(std::move(result));
  }
};
template <> struct py_backend::converter<pal_shell::RouteContext> {
  static PyObject* to(context_t&, pal_shell::RouteContext const& value) {
    using namespace route_policy_py;
    py_backend::object_ref result(PyDict_New(), py_backend::ref_policy::owned);
    if(!result) return nullptr;
    for(unsigned i = 0; i < domain::route_flag_names.size(); ++i)
      if(value.policy.present & (1U << i)) {
        if(PyDict_SetItemString(result.get(), domain::route_flag_names[i], value.policy.flags & (1U << i) ? Py_True : Py_False)) return nullptr;
      }
    py_backend::object_ref origin(text(value.origin), py_backend::ref_policy::owned),
        target(PyLong_FromUnsignedLongLong(value.target), py_backend::ref_policy::owned);
    if(!origin || !target || PyDict_SetItemString(result.get(), "origin_turn", origin.get()) || PyDict_SetItemString(result.get(), "target", target.get()))
      return nullptr;
    if(value.policy.status_present) {
      py_backend::object_ref status(value.policy.status ? text(*value.policy.status) : Py_NewRef(Py_None), py_backend::ref_policy::owned);
      if(!status || PyDict_SetItemString(result.get(), "latest_status", status.get())) return nullptr;
    }
    return result.release();
  }
};
template <> struct py_backend::converter<pal_shell::RouteObservation> {
  static optional<pal_shell::RouteObservation> from(context_t&, PyObject* raw) {
    auto input = observation_snapshot_py::read(raw);
    if(!input) return {};
    auto epoch = route_policy_py::read_text(PyDict_GetItemString(raw, "runtime_epoch"));
    auto native = epoch ? observation_snapshot_py::counter(raw, "session_id") : std::nullopt;
    if(!native) return {};
    pal_shell::RouteObservation result;
    result.epoch = std::move(*epoch);
    result.native = *native;
    if(auto* output = PyDict_GetItemString(raw, "output_id")) {
      auto parsed = route_policy_py::read_text(output);
      if(!parsed) return {};
      result.output = std::move(*parsed);
    }
    result.status = std::get<std::string>(input->fields[static_cast<std::size_t>(::pal::shell::domain::ObservationField::status)].value);
    result.order = input->order;
    return optional<pal_shell::RouteObservation>(std::move(result));
  }
};
template <> struct py_backend::converter<pal_shell::RouteAdoption> {
  static PyObject* to(context_t&, pal_shell::RouteAdoption const& value) {
    py_backend::object_ref result(route_policy_py::text(value.value), py_backend::ref_policy::owned);
    return result ? Py_BuildValue("(iKO)", value.code, static_cast<unsigned long long>(value.session), result.get()) : nullptr;
  }
};
template <> struct py_backend::converter<pal_shell::RouteEventOwner> {
  static PyObject* to(context_t&, pal_shell::RouteEventOwner const& value) {
    return Py_BuildValue("(IK)", value.decision, static_cast<unsigned long long>(value.handle));
  }
};
template <> struct py_backend::converter<pal_shell::RouteTurns> {
  static PyObject* to(context_t&, pal_shell::RouteTurns const& value) {
    py_backend::object_ref result(PyList_New(value.values.size()), py_backend::ref_policy::owned);
    if(!result) return nullptr;
    for(std::size_t i = 0; i < value.values.size(); ++i) {
      auto* text = route_policy_py::text(value.values[i]);
      if(!text) return nullptr;
      PyList_SET_ITEM(result.get(), i, text);
    }
    return result.release();
  }
  static optional<pal_shell::RouteTurns> from(context_t&, PyObject* raw) {
    if(!PyList_CheckExact(raw)) {
      PyErr_SetString(PyExc_TypeError, "retiring turns must be an owning list");
      return {};
    }
    pal_shell::RouteTurns result;
    for(Py_ssize_t i = 0; i < PyList_GET_SIZE(raw); ++i) {
      auto value = route_policy_py::read_text(PyList_GET_ITEM(raw, i));
      if(!value) return {};
      result.values.push_back(std::move(*value));
    }
    return optional<pal_shell::RouteTurns>(std::move(result));
  }
};
template <> struct py_backend::converter<pal_shell::RouteGroups> {
  static PyObject* to(context_t&, pal_shell::RouteGroups const& value) {
    py_backend::object_ref result(PyList_New(value.values.size()), py_backend::ref_policy::owned);
    if(!result) return nullptr;
    Py_ssize_t i = 0;
    for(auto const& [target, epoch] : value.values) {
      py_backend::object_ref text(route_policy_py::text(epoch), py_backend::ref_policy::owned);
      auto* item = text ? Py_BuildValue("(KO)", static_cast<unsigned long long>(target), text.get()) : nullptr;
      if(!item) return nullptr;
      PyList_SET_ITEM(result.get(), i++, item);
    }
    return result.release();
  }
};
template <> struct py_backend::converter<pal_shell::RouteExecutions> {
  static PyObject* to(context_t&, pal_shell::RouteExecutions const& value) {
    py_backend::object_ref result(PyList_New(value.values.size()), py_backend::ref_policy::owned);
    if(!result) return nullptr;
    Py_ssize_t i = 0;
    for(auto const& r : value.values) {
      py_backend::object_ref item(PyDict_New(), py_backend::ref_policy::owned);
      if(!item) return nullptr;
      for(auto const& [key, data] :
          {std::pair{"operation_id", &r.operation}, {"epoch", &r.epoch}, {"state", &r.state}, {"output_id", &r.output}, {"kind", &r.kind}}) {
        py_backend::object_ref text(route_policy_py::text(*data), py_backend::ref_policy::owned);
        if(!text || PyDict_SetItemString(item.get(), key, text.get())) return nullptr;
      }
      py_backend::object_ref session(PyLong_FromUnsignedLongLong(r.session), py_backend::ref_policy::owned);
      if(!session || PyDict_SetItemString(item.get(), "session_id", session.get()) ||
         PyDict_SetItemString(item.get(), "hold_output", r.hold ? Py_True : Py_False) ||
         PyDict_SetItemString(item.get(), "control", r.control ? Py_True : Py_False) ||
         (r.privileged && PyDict_SetItemString(item.get(), "unsigned", r.unsigned_grant ? Py_True : Py_False)))
        return nullptr;
      PyList_SET_ITEM(result.get(), i++, item.release());
    }
    return result.release();
  }
};
}
