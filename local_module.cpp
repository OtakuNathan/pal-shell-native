// Minimal local IPC/receipt ABI. No remote registry, credentials, Engine or
// protected helper is linked into the role's transport module.
#include "native/bindings/local_host_transport.hpp"
#include "native/bindings/lifecycle_reply.hpp"
#include "native/bindings/retained_reply.hpp"
#include "native/bindings/observation_ledger.hpp"
#include "native/bindings/host_recovery.hpp"
#include "native/bindings/output_cache.hpp"
#include "native/bindings/snapshot_streamer.hpp"
namespace portal::pal_shell { using id_t = std::uint64_t; }
#define PORTAL_IMPORT_DEF "service_import.def"
#define PORTAL_EXPORT_DEF "local_export.def"
#include "portal/portal.h"
#include "native/bindings/observation_ledger_reply.hpp"
#include "native/bindings/observation_snapshot.hpp"
#include "native/bindings/session_policy.hpp"
#include "native/bindings/pending_output.hpp"
namespace portal {
template<> struct py_backend::converter<bool> {
  static PyObject* to(context_t&, bool value) { return PyBool_FromLong(value); }
  static optional<bool> from(context_t&, PyObject* value) {
    return PyBool_Check(value) ? optional<bool>(value == Py_True) : optional<bool>{};
  }
};
template<> struct py_backend::converter<pal_shell::id_t> {
  static PyObject* to(context_t&, pal_shell::id_t value) { return PyLong_FromUnsignedLongLong(value); }
  static optional<pal_shell::id_t> from(context_t&, PyObject* value) {
    if(!PyLong_CheckExact(value)) return {};
    auto result = PyLong_AsUnsignedLongLong(value);
    if(PyErr_Occurred()) { PyErr_Clear(); return {}; }
    return optional<pal_shell::id_t>(result);
  }
};
}
namespace { PyModuleDef definition = {PyModuleDef_HEAD_INIT, "_pal_shell_local", "Local FF/Lease/Portal transport", -1, nullptr}; }
PyMODINIT_FUNC PyInit__pal_shell_local() {
  auto* result = PyModule_Create(&definition);
  if(!result) return nullptr;
  if(shell_reply::register_type(result, "_pal_shell_local.RetainedReply")) { Py_DECREF(result); return nullptr; }
  try {
    static auto* registration = new portal::py_backend::export_context_t;
    portal::py_backend::module_t module(result, portal::py_backend::ref_policy::borrowed);
    portal::exports::LocalHostTransport::register_all(*registration, module);
    portal::exports::LifecycleReply::register_all(*registration, module);
    portal::exports::ObservationLedger::register_all(*registration, module);
    portal::exports::HostRecovery::register_all(*registration, module);
    portal::exports::OutputCache::register_all(*registration, module);
    portal::exports::SnapshotStreamer::register_all(*registration, module);
    if(PyModule_AddIntConstant(result, "OUTPUT_CACHE_VERSION", 2) || PyModule_AddIntConstant(result, "SNAPSHOT_STREAMER_VERSION", 1)) { Py_DECREF(result); return nullptr; }
    if(PyModule_AddIntConstant(result, "OBSERVATION_LEDGER_VERSION", 5) || PyModule_AddIntConstant(result, "HOST_RECOVERY_VERSION", 3)) { Py_DECREF(result); return nullptr; }
    if(portal::session_policy_py::register_fields(result)) { Py_DECREF(result); return nullptr; }
    if(PyModule_AddIntConstant(result, "LOCAL_HOST_TRANSPORT_VERSION", 1)) { Py_DECREF(result); return nullptr; }
    return result;
  } catch(std::exception const& error) {
    Py_DECREF(result);
    PyErr_SetString(PyExc_RuntimeError, error.what());
    return nullptr;
  }
}
