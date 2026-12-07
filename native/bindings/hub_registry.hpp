#pragma once
#include "native/service/hub_registry.hpp"
#include "portal/backends/python.h"
#include <cstdint>
#include <string>

namespace portal::pal_shell {
using HubResolveReply = ::pal::shell::service::hub_registry::ResolveReply;

class HubRegistry final : public ::pal::shell::service::hub_registry::Service {
public:
  explicit HubRegistry(bool) : Service() {}
  int add_target(std::int64_t target, std::string name, std::string shortcut, std::string worker_id, std::string binding, bool direct_local_unix) {
    return Service::add_target({target, std::move(name), std::move(shortcut), std::move(worker_id), std::move(binding), direct_local_unix});
  }
  int upsert_target(std::int64_t target, std::string name, std::string shortcut, std::string worker_id, std::string binding, bool direct_local_unix) {
    return Service::upsert_target({target, std::move(name), std::move(shortcut), std::move(worker_id), std::move(binding), direct_local_unix});
  }
};
} // namespace portal::pal_shell

namespace portal {
template <> struct py_backend::converter<pal_shell::HubResolveReply> {
  static PyObject* to(context_t&, pal_shell::HubResolveReply const& v) {
    if(!v.ok) { return Py_BuildValue("(Osss)", Py_False, v.error_code.c_str(), v.error_message.c_str(), ""); }
    py_backend::object_ref dict(PyDict_New(), py_backend::ref_policy::owned);
    if(!dict) return nullptr;
    auto set = [&](char const* k, PyObject* val) -> bool {
      if(!val) return false;
      const int rc = PyDict_SetItemString(dict.get(), k, val);
      Py_DECREF(val);
      return rc == 0;
    };
    if(!set("target", PyLong_FromLongLong(v.target)) ||
       !set("target_name", PyUnicode_FromStringAndSize(v.target_name.data(), static_cast<Py_ssize_t>(v.target_name.size()))) ||
       !set("worker_id", PyUnicode_FromStringAndSize(v.worker_id.data(), static_cast<Py_ssize_t>(v.worker_id.size()))) ||
       !set("binding", PyUnicode_FromStringAndSize(v.binding.data(), static_cast<Py_ssize_t>(v.binding.size())))) {
      return nullptr;
    }
    return Py_BuildValue("(OO)", Py_True, dict.get());
  }
};
} // namespace portal
