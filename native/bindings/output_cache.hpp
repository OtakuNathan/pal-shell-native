#pragma once
#include "native/service/output_cache.hpp"
#include "portal/backends/python.h"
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
}
namespace portal {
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
