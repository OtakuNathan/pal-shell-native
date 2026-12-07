#pragma once
#include "native/service/snapshot_streamer.hpp"
#include "portal/backends/python.h"
#include <cstdint>
#include <string>
#include <vector>

namespace portal::pal_shell {
using SnapshotStreamSpec = ::pal::shell::service::snapshot_streamer::StreamSpec;
using SnapshotChunkReply = ::pal::shell::service::snapshot_streamer::ChunkReply;
using SnapshotSpans = std::vector<::pal::shell::service::snapshot_streamer::Span>;

struct SnapshotBytes {
  std::string value;
};

class SnapshotStreamer final : public ::pal::shell::service::snapshot_streamer::Service {
public:
  SnapshotStreamer(SnapshotBytes header, SnapshotStreamSpec out_spec, SnapshotStreamSpec err_spec)
      : Service(std::move(header.value), std::move(out_spec), std::move(err_spec)) {}
};
} // namespace portal::pal_shell

namespace portal {
template <> struct py_backend::converter<pal_shell::SnapshotBytes> {
  static optional<pal_shell::SnapshotBytes> from(context_t&, PyObject* obj) {
    if(!PyBytes_Check(obj)) {
      PyErr_SetString(PyExc_TypeError, "expected bytes");
      return {};
    }
    char* data = nullptr;
    Py_ssize_t size = 0;
    if(PyBytes_AsStringAndSize(obj, &data, &size) < 0) return {};
    return optional<pal_shell::SnapshotBytes>(pal_shell::SnapshotBytes{std::string(data, static_cast<std::size_t>(size))});
  }
};

template <> struct py_backend::converter<pal_shell::SnapshotStreamSpec> {
  static optional<pal_shell::SnapshotStreamSpec> from(context_t&, PyObject* obj) {
    if(!PyTuple_Check(obj) || PyTuple_GET_SIZE(obj) != 4) {
      PyErr_SetString(PyExc_TypeError, "stream spec must be (path, inline_bytes, start, end)");
      return {};
    }
    pal_shell::SnapshotStreamSpec spec;
    PyObject* p = PyTuple_GET_ITEM(obj, 0);
    PyObject* b = PyTuple_GET_ITEM(obj, 1);
    PyObject* s = PyTuple_GET_ITEM(obj, 2);
    PyObject* e = PyTuple_GET_ITEM(obj, 3);
    if(p != Py_None) {
      if(!PyUnicode_Check(p)) {
        PyErr_SetString(PyExc_TypeError, "stream path must be str or None");
        return {};
      }
      PyObject* fs = PyUnicode_EncodeFSDefault(p);
      if(!fs) return {};
      spec.path.assign(PyBytes_AS_STRING(fs), static_cast<std::size_t>(PyBytes_GET_SIZE(fs)));
      Py_DECREF(fs);
    }
    if(b != Py_None) {
      if(!PyBytes_Check(b)) {
        PyErr_SetString(PyExc_TypeError, "inline stream must be bytes or None");
        return {};
      }
      spec.has_inline = true;
      spec.inline_bytes.assign(PyBytes_AS_STRING(b), static_cast<std::size_t>(PyBytes_GET_SIZE(b)));
    }
    if(!PyLong_CheckExact(s) || !PyLong_CheckExact(e)) {
      PyErr_SetString(PyExc_TypeError, "stream bounds must be integers");
      return {};
    }
    long long sv = PyLong_AsLongLong(s);
    long long ev = PyLong_AsLongLong(e);
    if(PyErr_Occurred()) return {};
    if(sv < 0 || ev < 0) {
      PyErr_SetString(PyExc_OSError, "shell output snapshot bounds moved backwards");
      return {};
    }
    spec.start = static_cast<std::uint64_t>(sv);
    spec.end = static_cast<std::uint64_t>(ev);
    return optional<pal_shell::SnapshotStreamSpec>(std::move(spec));
  }
};

template <> struct py_backend::converter<pal_shell::SnapshotChunkReply> {
  static PyObject* to(context_t&, pal_shell::SnapshotChunkReply const& value) {
    PyObject* bytes = PyBytes_FromStringAndSize(value.bytes.data(), static_cast<Py_ssize_t>(value.bytes.size()));
    PyObject* err = PyUnicode_FromStringAndSize(value.error.data(), static_cast<Py_ssize_t>(value.error.size()));
    if(!bytes || !err) {
      Py_XDECREF(bytes);
      Py_XDECREF(err);
      return nullptr;
    }
    PyObject* tup = PyTuple_New(3);
    if(!tup) {
      Py_DECREF(bytes);
      Py_DECREF(err);
      return nullptr;
    }
    PyTuple_SET_ITEM(tup, 0, PyLong_FromLong(value.code));
    PyTuple_SET_ITEM(tup, 1, bytes);
    PyTuple_SET_ITEM(tup, 2, err);
    return tup;
  }
};

template <> struct py_backend::converter<pal_shell::SnapshotSpans> {
  static PyObject* to(context_t&, pal_shell::SnapshotSpans const& value) {
    py_backend::object_ref list(PyList_New(static_cast<Py_ssize_t>(value.size())), py_backend::ref_policy::owned);
    if(!list) return nullptr;
    for(std::size_t i = 0; i < value.size(); ++i) {
      PyObject* label = PyUnicode_FromStringAndSize(value[i].label.data(), static_cast<Py_ssize_t>(value[i].label.size()));
      PyObject* b = PyLong_FromUnsignedLongLong(value[i].begin);
      PyObject* e = PyLong_FromUnsignedLongLong(value[i].end);
      if(!label || !b || !e) {
        Py_XDECREF(label);
        Py_XDECREF(b);
        Py_XDECREF(e);
        return nullptr;
      }
      PyObject* tup = PyTuple_New(3);
      if(!tup) {
        Py_DECREF(label);
        Py_DECREF(b);
        Py_DECREF(e);
        return nullptr;
      }
      PyTuple_SET_ITEM(tup, 0, label);
      PyTuple_SET_ITEM(tup, 1, b);
      PyTuple_SET_ITEM(tup, 2, e);
      PyList_SET_ITEM(list.get(), static_cast<Py_ssize_t>(i), tup);
    }
    return list.release();
  }
};
} // namespace portal
