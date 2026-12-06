#pragma once
#include <Python.h>
#include <memory>
namespace pal::shell::python {
struct Release { void operator()(PyObject* value) const noexcept { Py_XDECREF(value); } };
using Owned = std::unique_ptr<PyObject, Release>;
}
