#pragma once
#include "native/service/output_cache.hpp"
#include "portal/backends/python.h"
#include <optional>
namespace portal::pal_shell {
struct CacheBytes {
  ::pal::shell::service::output_cache::Buffer value;
};
class OutputCache final : public ::pal::shell::service::output_cache::Service {
public:
  explicit OutputCache(std::string directory) : Service(std::move(directory)) {}
  std::string cache_error(int value) const { return uv_strerror(value); }
  int cache_chunk(std::uint64_t id, CacheBytes bytes, std::uint64_t offset, std::uint64_t total) {
    return Service::cache_chunk(id, std::move(bytes.value), offset, total);
  }
};
using CacheStatus = ::pal::shell::service::output_cache::Status;
using CacheValue = ::pal::shell::service::output_cache::Value;
using LocalOutput = ::pal::shell::service::output_cache::LocalInput;
}
namespace portal {
template <> struct py_backend::converter<pal_shell::LocalOutput> {
  static optional<pal_shell::LocalOutput> from(context_t&, PyObject* object) {
    if(!PyDict_CheckExact(object)) {
      PyErr_SetString(PyExc_TypeError, "local output must be an owning dict");
      return {};
    }
    pal_shell::LocalOutput result;
    auto counter = [&](char const* name) -> std::optional<std::uint64_t> {
      auto* raw = PyDict_GetItemString(object, name);
      if(!raw) return PyErr_Occurred() ? std::nullopt : std::optional<std::uint64_t>(0);
      if(!PyLong_CheckExact(raw)) {
        PyErr_Format(PyExc_TypeError, "%s must be an integer", name);
        return std::nullopt;
      }
      auto value = PyLong_AsUnsignedLongLong(raw);
      if(PyErr_Occurred()) return std::nullopt;
      return static_cast<std::uint64_t>(value);
    };
    const char* paths[]{"stdout_path", "stderr_path"};
    const char* totals[]{"stdout_total", "stderr_total"};
    const char* offsets[]{"stdout_offset", "stderr_offset"};
    const char* bytes[]{"stdout_bytes", "stderr_bytes"};
    for(unsigned s = 0; s < 2; ++s) {
      auto total = counter(totals[s]);
      auto offset = total ? counter(offsets[s]) : std::nullopt;
      if(!offset) return {};
      result.totals[s] = *total;
      result.offsets[s] = *offset;
      auto* path = PyDict_GetItemString(object, paths[s]);
      if(path && path != Py_None) {
        if(!PyUnicode_CheckExact(path)) {
          PyErr_SetString(PyExc_TypeError, "output path must be text");
          return {};
        }
        Py_ssize_t size = 0;
        auto* data = PyUnicode_AsUTF8AndSize(path, &size);
        if(!data) return {};
        result.paths[s].assign(data, static_cast<std::size_t>(size));
      }
      auto* raw = PyDict_GetItemString(object, bytes[s]);
      if(raw) {
        if(!PyBytes_CheckExact(raw)) {
          PyErr_SetString(PyExc_TypeError, "inline output must be owning bytes");
          return {};
        }
        auto size = static_cast<std::uint64_t>(PyBytes_GET_SIZE(raw));
        if(result.offsets[s] > size || result.totals[s] > size - result.offsets[s]) {
          PyErr_SetString(PyExc_ValueError, "inline output is shorter than its snapshot");
          return {};
        }
        if(!result.bytes[s].append(PyBytes_AS_STRING(raw) + result.offsets[s], static_cast<std::size_t>(result.totals[s]))) {
          PyErr_NoMemory();
          return {};
        }
        result.inlined[s] = true;
      }
    }
    return optional<pal_shell::LocalOutput>(std::move(result));
  }
};
template <> struct py_backend::converter<pal_shell::CacheBytes> {
  static optional<pal_shell::CacheBytes> from(context_t&, PyObject* object) {
    if(!PyBytes_CheckExact(object)) {
      PyErr_SetString(PyExc_TypeError, "output chunk must be owning bytes");
      return {};
    }
    pal_shell::CacheBytes result;
    auto size = PyBytes_GET_SIZE(object);
    if(size > 256 * 1024) {
      PyErr_SetString(PyExc_ValueError, "output chunk exceeds its native bound");
      return {};
    }
    if(!result.value.append(PyBytes_AS_STRING(object), static_cast<std::size_t>(size))) {
      PyErr_NoMemory();
      return {};
    }
    return optional<pal_shell::CacheBytes>(std::move(result));
  }
};
template <> struct py_backend::converter<pal_shell::CacheStatus> {
  static PyObject* to(context_t&, pal_shell::CacheStatus const& value) {
    auto* result = Py_BuildValue("(iKIIKKKi)", value.code, static_cast<unsigned long long>(value.ticket), value.stage, value.stream,
                                 static_cast<unsigned long long>(value.offset), static_cast<unsigned long long>(value.length),
                                 static_cast<unsigned long long>(value.total), value.error);
    if(!result && value.publication) (void)value.publication->cache_abandon(value.ticket);
    return result;
  }
};
template <> struct py_backend::converter<pal_shell::CacheValue> {
  static PyObject* to(context_t&, pal_shell::CacheValue const& value) {
    auto* reply = PyTuple_New(6);
    if(!reply) return nullptr;
    PyObject* fields[]{PyLong_FromLong(value.code),
                       PyLong_FromLong(value.error),
                       PyUnicode_DecodeFSDefaultAndSize(value.paths[0].data(), value.paths[0].size()),
                       PyUnicode_DecodeFSDefaultAndSize(value.paths[1].data(), value.paths[1].size()),
                       PyBytes_FromStringAndSize(value.bytes[0].bytes.get(), value.bytes[0].size),
                       PyBytes_FromStringAndSize(value.bytes[1].bytes.get(), value.bytes[1].size)};
    for(auto* field : fields)
      if(!field) {
        for(auto* owned : fields) Py_XDECREF(owned);
        Py_DECREF(reply);
        return nullptr;
      }
    for(unsigned i = 0; i < 6; ++i) PyTuple_SET_ITEM(reply, i, fields[i]);
    return reply;
  }
};
}
