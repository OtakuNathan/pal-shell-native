#pragma once
#include "native/service/common_worker.hpp"
#include "portal/backends/python.h"
#include <cstdint>
#include <string>

namespace portal::pal_shell {
struct WorkerBytes {
  std::string value;
};
using WorkerSnapshotProof = ::pal::shell::service::common_worker::SnapshotProof;
using WorkerValidation = ::pal::shell::service::common_worker::ValidationOutcome;
using WorkerSubmitCheck = ::pal::shell::service::common_worker::SubmitCheck;
using WorkerSessionCheck = ::pal::shell::service::common_worker::SessionCheck;

class CommonWorker final : public ::pal::shell::service::common_worker::Service {
public:
  CommonWorker(std::string epoch, WorkerBytes key, std::uint64_t output_limit, std::uint64_t retained_limit, std::uint64_t operation_limit)
      : Service(std::move(epoch), std::move(key.value), output_limit, retained_limit, operation_limit) {}
  WorkerValidation check_submit(WorkerSubmitCheck input) const { return ::pal::shell::service::common_worker::validate_submit(std::move(input)); }
  WorkerValidation check_session(WorkerSessionCheck input) const { return ::pal::shell::service::common_worker::validate_session(std::move(input)); }
};
} // namespace portal::pal_shell

namespace portal {
template <> struct py_backend::converter<pal_shell::WorkerBytes> {
  static optional<pal_shell::WorkerBytes> from(context_t&, PyObject* object) {
    if(!PyBytes_Check(object)) {
      PyErr_SetString(PyExc_TypeError, "bytes required");
      return {};
    }
    const char* data = nullptr;
    Py_ssize_t size = 0;
    if(PyBytes_AsStringAndSize(object, const_cast<char**>(&data), &size) < 0) return {};
    return optional<pal_shell::WorkerBytes>(pal_shell::WorkerBytes{std::string(data, static_cast<std::size_t>(size))});
  }
};

template <> struct py_backend::converter<pal_shell::WorkerSnapshotProof> {
  static PyObject* to(context_t&, pal_shell::WorkerSnapshotProof const& v) {
    if(!v.ok) Py_RETURN_NONE;
    py_backend::object_ref tok(PyUnicode_FromStringAndSize(v.token.data(), static_cast<Py_ssize_t>(v.token.size())), py_backend::ref_policy::owned);
    if(!tok) return nullptr;
    return Py_BuildValue("(OKK)", tok.get(), static_cast<unsigned long long>(v.stdout_total), static_cast<unsigned long long>(v.stderr_total));
  }
};

template <> struct py_backend::converter<pal_shell::WorkerValidation> {
  static PyObject* to(context_t&, pal_shell::WorkerValidation const& v) {
    return Py_BuildValue("(Oss)", v.ok ? Py_True : Py_False, v.code.c_str(), v.message.c_str());
  }
};

template <> struct py_backend::converter<pal_shell::WorkerSubmitCheck> {
  static optional<pal_shell::WorkerSubmitCheck> from(context_t&, PyObject* object) {
    if(!PyTuple_Check(object) || PyTuple_GET_SIZE(object) != 11) {
      PyErr_SetString(PyExc_TypeError, "expected 11-tuple for submit check");
      return {};
    }
    pal_shell::WorkerSubmitCheck out{};
    auto read_str = [](PyObject* item, std::string* dst) -> bool {
      if(!PyUnicode_Check(item)) return false;
      Py_ssize_t sz = 0;
      const char* s = PyUnicode_AsUTF8AndSize(item, &sz);
      if(!s) return false;
      dst->assign(s, static_cast<std::size_t>(sz));
      return true;
    };
    auto read_i64 = [](PyObject* item, std::int64_t* dst) -> bool {
      if(!PyLong_CheckExact(item) || PyBool_Check(item)) return false;
      int ovf = 0;
      long long v = PyLong_AsLongLongAndOverflow(item, &ovf);
      if(PyErr_Occurred() || ovf != 0) {
        PyErr_Clear();
        return false;
      }
      *dst = static_cast<std::int64_t>(v);
      return true;
    };
    if(!read_str(PyTuple_GET_ITEM(object, 0), &out.cmd) || !read_str(PyTuple_GET_ITEM(object, 1), &out.cwd)) return {};
    out.tty = PyObject_IsTrue(PyTuple_GET_ITEM(object, 2)) == 1;
    out.has_stdin = PyObject_IsTrue(PyTuple_GET_ITEM(object, 3)) == 1;
    std::int64_t stdin_sz = 0;
    if(!read_i64(PyTuple_GET_ITEM(object, 4), &stdin_sz) || stdin_sz < 0) return {};
    out.stdin_size = static_cast<std::size_t>(stdin_sz);
    out.has_wait = PyObject_IsTrue(PyTuple_GET_ITEM(object, 5)) == 1;
    if(!read_i64(PyTuple_GET_ITEM(object, 6), &out.wait_ms)) return {};
    out.has_timeout = PyObject_IsTrue(PyTuple_GET_ITEM(object, 7)) == 1;
    if(!read_i64(PyTuple_GET_ITEM(object, 8), &out.timeout_ms)) return {};
    out.stdin_supported = PyObject_IsTrue(PyTuple_GET_ITEM(object, 9)) == 1;
    out.is_windows = PyObject_IsTrue(PyTuple_GET_ITEM(object, 10)) == 1;
    return optional<pal_shell::WorkerSubmitCheck>(std::move(out));
  }
};

template <> struct py_backend::converter<pal_shell::WorkerSessionCheck> {
  static optional<pal_shell::WorkerSessionCheck> from(context_t&, PyObject* object) {
    if(!PyTuple_Check(object) || PyTuple_GET_SIZE(object) != 12) {
      PyErr_SetString(PyExc_TypeError, "expected 12-tuple for session check");
      return {};
    }
    pal_shell::WorkerSessionCheck out{};
    auto read_i64 = [](PyObject* item, std::int64_t* dst) -> bool {
      if(!PyLong_CheckExact(item) || PyBool_Check(item)) return false;
      int ovf = 0;
      long long v = PyLong_AsLongLongAndOverflow(item, &ovf);
      if(PyErr_Occurred() || ovf != 0) {
        PyErr_Clear();
        return false;
      }
      *dst = static_cast<std::int64_t>(v);
      return true;
    };
    if(!read_i64(PyTuple_GET_ITEM(object, 0), &out.session_id)) return {};
    PyObject* act = PyTuple_GET_ITEM(object, 1);
    if(!PyUnicode_Check(act)) return {};
    Py_ssize_t sz = 0;
    const char* s = PyUnicode_AsUTF8AndSize(act, &sz);
    if(!s) return {};
    out.action.assign(s, static_cast<std::size_t>(sz));
    out.has_wait = PyObject_IsTrue(PyTuple_GET_ITEM(object, 2)) == 1;
    if(!read_i64(PyTuple_GET_ITEM(object, 3), &out.wait_ms)) return {};
    out.has_extend = PyObject_IsTrue(PyTuple_GET_ITEM(object, 4)) == 1;
    if(!read_i64(PyTuple_GET_ITEM(object, 5), &out.extend_by_ms)) return {};
    out.has_rows = PyObject_IsTrue(PyTuple_GET_ITEM(object, 6)) == 1;
    if(!read_i64(PyTuple_GET_ITEM(object, 7), &out.rows)) return {};
    out.has_columns = PyObject_IsTrue(PyTuple_GET_ITEM(object, 8)) == 1;
    if(!read_i64(PyTuple_GET_ITEM(object, 9), &out.columns)) return {};
    out.privileged_owner = PyObject_IsTrue(PyTuple_GET_ITEM(object, 10)) == 1;
    out.session_known = PyObject_IsTrue(PyTuple_GET_ITEM(object, 11)) == 1;
    return optional<pal_shell::WorkerSessionCheck>(std::move(out));
  }
};
} // namespace portal
