#pragma once
#include "native/service/host_file_retention.hpp"
#include "portal/backends/python.h"
#include <cstdint>
#include <string>
#include <vector>

namespace portal::pal_shell {
using FileRetentionStrings = std::vector<std::string>;
using FileRetentionScopeView = ::pal::shell::service::host_file_retention::ScopeView;
using FileRetentionCallRecord = ::pal::shell::service::host_file_retention::CallRecord;
using FileRetentionReleases = ::pal::shell::service::host_file_retention::ReleaseLists;
using FileRetentionSnapshot = ::pal::shell::service::host_file_retention::Snapshot;

class HostFileRetention final : public ::pal::shell::service::host_file_retention::Service {
public:
  explicit HostFileRetention(bool) {}
};
} // namespace portal::pal_shell

namespace portal {
namespace host_file_py {
inline bool set_item(PyObject* dict, char const* key, PyObject* value) {
  if(!value) return false;
  const int rc = PyDict_SetItemString(dict, key, value);
  Py_DECREF(value);
  return rc == 0;
}

inline PyObject* to_str(std::string const& s) { return PyUnicode_FromStringAndSize(s.data(), static_cast<Py_ssize_t>(s.size())); }

inline PyObject* str_list(std::vector<std::string> const& items) {
  py_backend::object_ref list(PyList_New(static_cast<Py_ssize_t>(items.size())), py_backend::ref_policy::owned);
  if(!list) return nullptr;
  for(std::size_t i = 0; i < items.size(); ++i) {
    auto* s = to_str(items[i]);
    if(!s) return nullptr;
    PyList_SET_ITEM(list.get(), static_cast<Py_ssize_t>(i), s);
  }
  return list.release();
}

inline bool read_str(PyObject* obj, std::string& out) {
  if(!PyUnicode_Check(obj)) {
    PyErr_SetString(PyExc_TypeError, "expected string");
    return false;
  }
  Py_ssize_t len = 0;
  const char* data = PyUnicode_AsUTF8AndSize(obj, &len);
  if(!data) return false;
  out.assign(data, static_cast<std::size_t>(len));
  return true;
}

inline bool read_str_list(PyObject* obj, std::vector<std::string>& out) {
  py_backend::object_ref seq(PySequence_Fast(obj, "expected sequence of strings"), py_backend::ref_policy::owned);
  if(!seq) return false;
  const Py_ssize_t n = PySequence_Fast_GET_SIZE(seq.get());
  auto** items = PySequence_Fast_ITEMS(seq.get());
  out.clear();
  out.reserve(static_cast<std::size_t>(n));
  for(Py_ssize_t i = 0; i < n; ++i) {
    std::string s;
    if(!read_str(items[i], s)) return false;
    out.push_back(std::move(s));
  }
  return true;
}

inline PyObject* scope_to_dict(pal_shell::FileRetentionScopeView const& v) {
  if(!v.present) Py_RETURN_NONE;
  py_backend::object_ref dict(PyDict_New(), py_backend::ref_policy::owned);
  if(!dict) return nullptr;
  py_backend::object_ref live(PyDict_New(), py_backend::ref_policy::owned);
  py_backend::object_ref unresolved(PyDict_New(), py_backend::ref_policy::owned);
  if(!live || !unresolved) return nullptr;
  for(auto const& [rid, item] : v.live) {
    PyObject* oid_o = to_str(item.operation_id);
    PyObject* man_o = to_str(item.manifest_json);
    if(!oid_o || !man_o) {
      Py_XDECREF(oid_o);
      Py_XDECREF(man_o);
      return nullptr;
    }
    py_backend::object_ref tup(PyTuple_New(2), py_backend::ref_policy::owned);
    if(!tup) {
      Py_DECREF(oid_o);
      Py_DECREF(man_o);
      return nullptr;
    }
    PyTuple_SET_ITEM(tup.get(), 0, oid_o);
    PyTuple_SET_ITEM(tup.get(), 1, man_o);
    if(PyDict_SetItemString(live.get(), rid.c_str(), tup.get()) < 0) return nullptr;
  }
  for(auto const& [oid, item] : v.unresolved) {
    py_backend::object_ref entry(PyDict_New(), py_backend::ref_policy::owned);
    if(!entry || !set_item(entry.get(), "action", to_str(item.action)) || !set_item(entry.get(), "call_id", to_str(item.call_id))) return nullptr;
    if(PyDict_SetItemString(unresolved.get(), oid.c_str(), entry.get()) < 0) return nullptr;
  }
  PyObject* vis = v.has_visible ? str_list(v.visible) : (Py_INCREF(Py_None), Py_None);
  if(!set_item(dict.get(), "key", to_str(v.key)) || !set_item(dict.get(), "scope", to_str(v.scope)) ||
     !set_item(dict.get(), "target", PyLong_FromLongLong(v.target)) || !set_item(dict.get(), "target_name", to_str(v.target_name)) ||
     !set_item(dict.get(), "worker_id", to_str(v.worker_id)) || !set_item(dict.get(), "binding", to_str(v.binding)) ||
     !set_item(dict.get(), "epoch", to_str(v.epoch)) || !set_item(dict.get(), "lifetime", to_str(v.lifetime)) ||
     !set_item(dict.get(), "revision", PyLong_FromLongLong(v.revision)) || !set_item(dict.get(), "acked", PyLong_FromLongLong(v.acked)) ||
     !set_item(dict.get(), "closed", PyBool_FromLong(v.closed)) || !set_item(dict.get(), "needs_sync", PyBool_FromLong(v.needs_sync)) ||
     !set_item(dict.get(), "live", live.release()) || !set_item(dict.get(), "pending", str_list(v.pending)) ||
     !set_item(dict.get(), "unresolved", unresolved.release()) || !set_item(dict.get(), "visible", vis) ||
     !set_item(dict.get(), "garbage", str_list(v.garbage)) || !set_item(dict.get(), "receipt_releases", str_list(v.receipt_releases))) {
    return nullptr;
  }
  return dict.release();
}
} // namespace host_file_py

template <> struct py_backend::converter<std::int64_t> {
  static PyObject* to(context_t&, std::int64_t value) { return PyLong_FromLongLong(value); }
  static optional<std::int64_t> from(context_t&, PyObject* value) {
    if(!PyLong_CheckExact(value) || PyBool_Check(value)) return {};
    const auto converted = PyLong_AsLongLong(value);
    if(PyErr_Occurred()) {
      PyErr_Clear();
      return {};
    }
    return optional<std::int64_t>(static_cast<std::int64_t>(converted));
  }
};

template <> struct py_backend::converter<pal_shell::FileRetentionStrings> {
  static PyObject* to(context_t&, pal_shell::FileRetentionStrings const& value) { return host_file_py::str_list(value); }
  static optional<pal_shell::FileRetentionStrings> from(context_t&, PyObject* obj) {
    pal_shell::FileRetentionStrings out;
    if(!host_file_py::read_str_list(obj, out)) return {};
    return optional<pal_shell::FileRetentionStrings>(std::move(out));
  }
};

template <> struct py_backend::converter<pal_shell::FileRetentionScopeView> {
  static PyObject* to(context_t&, pal_shell::FileRetentionScopeView const& value) { return host_file_py::scope_to_dict(value); }
};

template <> struct py_backend::converter<pal_shell::FileRetentionCallRecord> {
  static PyObject* to(context_t&, pal_shell::FileRetentionCallRecord const& value) {
    if(value.key.empty()) Py_RETURN_NONE;
    PyObject* k = host_file_py::to_str(value.key);
    PyObject* o = host_file_py::to_str(value.operation_id);
    PyObject* t = host_file_py::to_str(value.turn);
    if(!k || !o || !t) {
      Py_XDECREF(k);
      Py_XDECREF(o);
      Py_XDECREF(t);
      return nullptr;
    }
    PyObject* tup = PyTuple_New(3);
    if(!tup) {
      Py_DECREF(k);
      Py_DECREF(o);
      Py_DECREF(t);
      return nullptr;
    }
    PyTuple_SET_ITEM(tup, 0, k);
    PyTuple_SET_ITEM(tup, 1, o);
    PyTuple_SET_ITEM(tup, 2, t);
    return tup;
  }
};

template <> struct py_backend::converter<pal_shell::FileRetentionReleases> {
  static PyObject* to(context_t&, pal_shell::FileRetentionReleases const& value) {
    PyObject* g = host_file_py::str_list(value.garbage);
    PyObject* r = host_file_py::str_list(value.receipt_releases);
    if(!g || !r) {
      Py_XDECREF(g);
      Py_XDECREF(r);
      return nullptr;
    }
    PyObject* tup = PyTuple_New(2);
    if(!tup) {
      Py_DECREF(g);
      Py_DECREF(r);
      return nullptr;
    }
    PyTuple_SET_ITEM(tup, 0, g);
    PyTuple_SET_ITEM(tup, 1, r);
    return tup;
  }
};

template <> struct py_backend::converter<pal_shell::FileRetentionSnapshot> {
  static PyObject* to(context_t&, pal_shell::FileRetentionSnapshot const& value) {
    py_backend::object_ref scopes(PyDict_New(), py_backend::ref_policy::owned);
    py_backend::object_ref calls(PyDict_New(), py_backend::ref_policy::owned);
    if(!scopes || !calls) return nullptr;
    for(auto const& s : value.scopes) {
      py_backend::object_ref entry(host_file_py::scope_to_dict(s), py_backend::ref_policy::owned);
      if(!entry || PyDict_SetItemString(scopes.get(), s.key.c_str(), entry.get()) < 0) return nullptr;
    }
    for(auto const& [cid, call] : value.calls) {
      py_backend::object_ref entry(PyDict_New(), py_backend::ref_policy::owned);
      if(!entry || !host_file_py::set_item(entry.get(), "key", host_file_py::to_str(call.key)) ||
         !host_file_py::set_item(entry.get(), "operation_id", host_file_py::to_str(call.operation_id)) ||
         !host_file_py::set_item(entry.get(), "turn", host_file_py::to_str(call.turn)) || PyDict_SetItemString(calls.get(), cid.c_str(), entry.get()) < 0) {
        return nullptr;
      }
    }
    PyObject* tup = PyTuple_New(2);
    if(!tup) return nullptr;
    PyTuple_SET_ITEM(tup, 0, scopes.release());
    PyTuple_SET_ITEM(tup, 1, calls.release());
    return tup;
  }
  static optional<pal_shell::FileRetentionSnapshot> from(context_t&, PyObject* obj) {
    if(!PyTuple_Check(obj) || PyTuple_GET_SIZE(obj) != 2) {
      PyErr_SetString(PyExc_TypeError, "snapshot must be a 2-tuple");
      return {};
    }
    PyObject* scopes_obj = PyTuple_GET_ITEM(obj, 0);
    PyObject* calls_obj = PyTuple_GET_ITEM(obj, 1);
    if(!PyDict_Check(scopes_obj) || !PyDict_Check(calls_obj)) {
      PyErr_SetString(PyExc_TypeError, "snapshot scopes and calls must be dicts");
      return {};
    }
    pal_shell::FileRetentionSnapshot out;
    PyObject *k = nullptr, *v = nullptr;
    Py_ssize_t pos = 0;
    while(PyDict_Next(scopes_obj, &pos, &k, &v)) {
      if(!PyDict_Check(v)) {
        PyErr_SetString(PyExc_TypeError, "scope entry must be dict");
        return {};
      }
      pal_shell::FileRetentionScopeView s;
      s.present = true;
      if(!host_file_py::read_str(k, s.key)) return {};
      auto req_str = [&](char const* name, std::string& dst, bool optional_empty = false) {
        auto* raw = PyDict_GetItemString(v, name);
        if(!raw || raw == Py_None) {
          if(optional_empty) return true;
          PyErr_Format(PyExc_ValueError, "missing %s", name);
          return false;
        }
        return host_file_py::read_str(raw, dst);
      };
      if(!req_str("scope", s.scope) || !req_str("target_name", s.target_name, true) || !req_str("worker_id", s.worker_id) || !req_str("binding", s.binding) ||
         !req_str("epoch", s.epoch) || !req_str("lifetime", s.lifetime)) {
        return {};
      }
      auto* tgt = PyDict_GetItemString(v, "target");
      auto* rev = PyDict_GetItemString(v, "revision");
      auto* cls = PyDict_GetItemString(v, "closed");
      if(!tgt || !PyLong_CheckExact(tgt) || !rev || !PyLong_CheckExact(rev) || !cls || !PyBool_Check(cls)) {
        PyErr_SetString(PyExc_ValueError, "invalid scope scalar fields");
        return {};
      }
      s.target = PyLong_AsLongLong(tgt);
      s.revision = PyLong_AsLongLong(rev);
      if(PyErr_Occurred()) return {};
      s.closed = cls == Py_True;
      auto* live_obj = PyDict_GetItemString(v, "live");
      if(live_obj && PyDict_Check(live_obj)) {
        PyObject *lk = nullptr, *lv = nullptr;
        Py_ssize_t lpos = 0;
        while(PyDict_Next(live_obj, &lpos, &lk, &lv)) {
          std::string rid, oid, man;
          if(!host_file_py::read_str(lk, rid) || !PyTuple_Check(lv) || PyTuple_GET_SIZE(lv) != 2 || !host_file_py::read_str(PyTuple_GET_ITEM(lv, 0), oid) ||
             !host_file_py::read_str(PyTuple_GET_ITEM(lv, 1), man)) {
            PyErr_SetString(PyExc_ValueError, "invalid live item");
            return {};
          }
          s.live.emplace(std::move(rid), ::pal::shell::service::host_file_retention::LiveItem{std::move(oid), std::move(man)});
        }
      }
      if(auto* pend = PyDict_GetItemString(v, "pending")) {
        if(!host_file_py::read_str_list(pend, s.pending)) return {};
      }
      if(auto* unres = PyDict_GetItemString(v, "unresolved"); unres && PyDict_Check(unres)) {
        PyObject *uk = nullptr, *uv = nullptr;
        Py_ssize_t upos = 0;
        while(PyDict_Next(unres, &upos, &uk, &uv)) {
          std::string oid, action, cid;
          if(!host_file_py::read_str(uk, oid) || !PyDict_Check(uv)) return {};
          if(auto* a = PyDict_GetItemString(uv, "action")) {
            if(!host_file_py::read_str(a, action)) return {};
          }
          if(auto* c = PyDict_GetItemString(uv, "call_id")) {
            if(!host_file_py::read_str(c, cid)) return {};
          }
          s.unresolved.emplace(std::move(oid), ::pal::shell::service::host_file_retention::UnresolvedItem{std::move(action), std::move(cid)});
        }
      }
      if(auto* vis = PyDict_GetItemString(v, "visible"); vis && vis != Py_None) {
        s.has_visible = true;
        if(!host_file_py::read_str_list(vis, s.visible)) return {};
      }
      if(auto* garb = PyDict_GetItemString(v, "garbage")) {
        if(!host_file_py::read_str_list(garb, s.garbage)) return {};
      }
      if(auto* rel = PyDict_GetItemString(v, "receipt_releases")) {
        if(!host_file_py::read_str_list(rel, s.receipt_releases)) return {};
      }
      out.scopes.push_back(std::move(s));
    }
    pos = 0;
    while(PyDict_Next(calls_obj, &pos, &k, &v)) {
      std::string cid;
      if(!host_file_py::read_str(k, cid) || !PyDict_Check(v)) return {};
      pal_shell::FileRetentionCallRecord rec;
      if(auto* ck = PyDict_GetItemString(v, "key")) {
        if(!host_file_py::read_str(ck, rec.key)) return {};
      }
      if(auto* co = PyDict_GetItemString(v, "operation_id")) {
        if(!host_file_py::read_str(co, rec.operation_id)) return {};
      }
      if(auto* ct = PyDict_GetItemString(v, "turn")) {
        if(!host_file_py::read_str(ct, rec.turn)) return {};
      }
      out.calls.emplace(std::move(cid), std::move(rec));
    }
    return optional<pal_shell::FileRetentionSnapshot>(std::move(out));
  }
};
} // namespace portal
