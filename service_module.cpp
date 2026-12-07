#include "native/service/portal_endpoint.hpp"
#include "portal/backends/python.h"
#include "native/bindings/service_codec.hpp"

namespace portal::pal_shell {
using EndpointId = unsigned long long;
struct EndpointBytes { ::pal::shell::service::portal_endpoint::Bytes value; };
struct BoundaryBytes { std::string value; };
struct EndpointCompletions { std::vector<::pal::shell::service::portal_endpoint::Completion> values; };
struct BoundaryRequests { std::vector<::pal::shell::service::standalone_worker::BoundaryRequest> values; };
struct EndpointCounts { std::array<std::uint64_t, 4> values; };
using EndpointIndexReply = ::pal::shell::service::common_worker::IndexReply;
using EndpointInspection = ::pal::shell::service::standalone_worker::OutputInspection;
class PortalPeer : public ::pal::shell::service::portal_endpoint::Peer {
public:
  using Peer::Peer;
  EndpointId submit(EndpointBytes input) { return Peer::submit(std::move(input.value)); }
  EndpointId lookup_owners(EndpointBytes input, EndpointBytes boundary) { return Peer::lookup_owners(std::move(input.value), std::move(boundary.value)); }
  EndpointCompletions drain() { return {Peer::drain()}; }
};
class PortalServer : public ::pal::shell::service::portal_endpoint::Server {
public:
  using Server::Server;
  BoundaryRequests drain() { return {Server::drain()}; }
  bool feedback(EndpointId id, BoundaryBytes payload) { return Server::feedback(id, std::move(payload.value)); }
  EndpointCounts counts() const { return {Server::counts()}; }
};
}

#define PORTAL_IMPORT_DEF "service_import.def"
#define PORTAL_EXPORT_DEF "service_export.def"
#include "portal/portal.h"

namespace portal {
template<> struct py_backend::converter<pal_shell::EndpointInspection> {
  static PyObject* to(context_t&, pal_shell::EndpointInspection value) {
    if(!value.snapshot) Py_RETURN_NONE;
    shell_service_py::Owned event(shell_service_py::snapshot(*value.snapshot));
    if(!event) return nullptr;
    shell_service_py::put(event.get(), "stdout_path", PyUnicode_DecodeFSDefaultAndSize(value.stdout_path.data(), value.stdout_path.size()));
    shell_service_py::put(event.get(), "stderr_path", PyUnicode_DecodeFSDefaultAndSize(value.stderr_path.data(), value.stderr_path.size()));
    return Py_BuildValue("{s:K,s:N,s:s}", "native_id", static_cast<unsigned long long>(value.snapshot->output_id), "event", event.release(),
      "execution", value.snapshot->execution.c_str());
  }
};
template<> struct py_backend::converter<pal_shell::EndpointIndexReply> {
  static PyObject* to(context_t&, pal_shell::EndpointIndexReply value) {
    return Py_BuildValue("(OKKs#)", value.valid ? Py_True : Py_False, static_cast<unsigned long long>(value.number),
      static_cast<unsigned long long>(value.aux), value.text.data(), static_cast<Py_ssize_t>(value.text.size()));
  }
};
template<> struct py_backend::converter<pal_shell::EndpointCounts> {
  static PyObject* to(context_t&, pal_shell::EndpointCounts input) {
    return Py_BuildValue("(KKKO)", static_cast<unsigned long long>(input.values[0]), static_cast<unsigned long long>(input.values[1]),
      static_cast<unsigned long long>(input.values[2]), input.values[3] ? Py_True : Py_False);
  }
};
template<> struct py_backend::converter<bool> {
  static PyObject* to(context_t&, bool value) { return PyBool_FromLong(value); }
  static optional<bool> from(context_t&, PyObject* value) {
    return PyBool_Check(value) ? optional<bool>(value == Py_True) : optional<bool>{};
  }
};
template<> struct py_backend::converter<pal_shell::EndpointId> {
  static PyObject* to(context_t&, pal_shell::EndpointId value) { return PyLong_FromUnsignedLongLong(value); }
  static optional<pal_shell::EndpointId> from(context_t&, PyObject* value) {
    if(!PyLong_CheckExact(value)) return {};
    auto result = PyLong_AsUnsignedLongLong(value);
    if(PyErr_Occurred()) { PyErr_Clear(); return {}; }
    return optional<pal_shell::EndpointId>(result);
  }
};
template<> struct py_backend::converter<pal_shell::EndpointBytes> {
  static optional<pal_shell::EndpointBytes> from(context_t&, PyObject* value) {
    if(!PyBytes_Check(value)) return {};
    char* data; Py_ssize_t size;
    if(PyBytes_AsStringAndSize(value, &data, &size) < 0 || size < 0 || size > 1024 * 1024) return {};
    return optional<pal_shell::EndpointBytes>(pal_shell::EndpointBytes{{data, data + size}});
  }
};
template<> struct py_backend::converter<pal_shell::BoundaryBytes> {
  static optional<pal_shell::BoundaryBytes> from(context_t&, PyObject* value) {
    if(!PyBytes_Check(value)) return {};
    char* data; Py_ssize_t size;
    if(PyBytes_AsStringAndSize(value, &data, &size) < 0 || size < 0 || size > 786432) return {};
    return optional<pal_shell::BoundaryBytes>(pal_shell::BoundaryBytes{std::string(data, size)});
  }
};
template<> struct py_backend::converter<pal_shell::EndpointCompletions> {
  static PyObject* to(context_t&, pal_shell::EndpointCompletions input) {
    object_ref result(PyList_New(input.values.size()), ref_policy::owned);
    if(!result) return nullptr;
    Py_ssize_t index = 0;
    for(auto& value : input.values) {
      auto* row = Py_BuildValue("(Ky#ssO)", static_cast<unsigned long long>(value.id), value.payload.data(),
        static_cast<Py_ssize_t>(value.payload.size()), value.error.c_str(), value.epoch.c_str(), value.boundary ? Py_True : Py_False);
      if(!row) return nullptr;
      PyList_SET_ITEM(result.get(), index++, row);
    }
    return result.release();
  }
};
template<> struct py_backend::converter<pal_shell::BoundaryRequests> {
  static PyObject* to(context_t&, pal_shell::BoundaryRequests input) {
    object_ref result(PyList_New(input.values.size()), ref_policy::owned);
    if(!result) return nullptr;
    Py_ssize_t index = 0;
    for(auto& value : input.values) {
      auto* row = Py_BuildValue("(Ksy#)", static_cast<unsigned long long>(value.id), value.method.c_str(),
        value.payload.data(), static_cast<Py_ssize_t>(value.payload.size()));
      if(!row) return nullptr;
      PyList_SET_ITEM(result.get(), index++, row);
    }
    return result.release();
  }
};
}

namespace {
PyMethodDef methods[] = {
  {"prepare", shell_service_py::prepare, METH_VARARGS, nullptr},
  {"parse", shell_service_py::parse, METH_VARARGS, nullptr},
  {"prepare_grant", shell_service_py::prepare_grant, METH_VARARGS, nullptr},
  {"parse_grant", shell_service_py::parse_grant, METH_O, nullptr},
  {"prepare_boundary", shell_service_py::prepare_boundary, METH_VARARGS, nullptr},
  {"parse_boundary", shell_service_py::parse_boundary, METH_O, nullptr},
  {"proof_token", shell_service_py::proof_token, METH_O, nullptr},
  {nullptr, nullptr, 0, nullptr}
};
PyModuleDef definition = {PyModuleDef_HEAD_INIT, "_pal_shell_service", "FF-owned Portal Shell endpoints", -1, methods};
}
PyMODINIT_FUNC PyInit__pal_shell_service() {
  auto* result = PyModule_Create(&definition);
  if(!result) return nullptr;
  auto* input_error = PyErr_NewException("_pal_shell_service.InputError", PyExc_ValueError, nullptr);
  if(!input_error || PyModule_AddObject(result, "InputError", input_error)) { Py_XDECREF(input_error); Py_DECREF(result); return nullptr; }
  try {
    static auto* registration = new portal::py_backend::export_context_t;
    portal::py_backend::module_t module(result, portal::py_backend::ref_policy::borrowed);
    portal::exports::PortalPeer::register_all(*registration, module);
    portal::exports::PortalServer::register_all(*registration, module);
    if(PyModule_AddIntConstant(result, "SERVICE_VERSION", 2) || PyModule_AddIntConstant(result, "PROTOCOL_VERSION", 4)
        || PyModule_AddIntConstant(result, "LOCAL_HOST_TRANSPORT_VERSION", 1)) { Py_DECREF(result); return nullptr; }
    return result;
  } catch(std::exception const& error) {
    Py_DECREF(result);
    PyErr_SetString(PyExc_RuntimeError, error.what());
    return nullptr;
  }
}
