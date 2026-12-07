#pragma once
#include "native/domain/client_waiter.hpp"
#include "native/bindings/python_refs.hpp"
#include <cstdint>
#include <new>

namespace shell_reply {
using Owned = pal::shell::python::Owned;
// The notification is only a wake hint. The Jacquard slot retains the owning
// result until its presentation consumer reads it, including cancelled waits.
struct Reply {
  PyObject_HEAD
  pal::shell::domain::ClientWaiter* lifecycle = nullptr;
  PyObject* notification = nullptr;
  PyObject* value = nullptr;
  std::uint64_t owner_thread = 0;
  bool failed = false;
};
inline bool checked(Reply* self) {
  if(self->owner_thread != PyThreadState_GetID(PyThreadState_Get())) {
    PyErr_SetString(PyExc_RuntimeError, "Reply must be used on its owner thread");
    return false;
  }
  if(!self->lifecycle) {
    PyErr_SetString(PyExc_RuntimeError, "Reply has been cleared");
    return false;
  }
  return true;
}
inline PyObject* create(PyTypeObject* type, PyObject* args, PyObject*) {
  PyObject* notification;
  if(!PyArg_ParseTuple(args, "O", &notification)) return nullptr;
  auto* self = reinterpret_cast<Reply*>(type->tp_alloc(type, 0));
  if(!self) return nullptr;
  self->owner_thread = PyThreadState_GetID(PyThreadState_Get());
  self->lifecycle = new(std::nothrow) pal::shell::domain::ClientWaiter;
  if(!self->lifecycle) { Py_DECREF(self); return PyErr_NoMemory(); }
  self->notification = Py_NewRef(notification);
  return reinterpret_cast<PyObject*>(self);
}
inline int traverse(Reply* self, visitproc visit, void* arg) {
  Py_VISIT(Py_TYPE(self));
  Py_VISIT(self->notification);
  Py_VISIT(self->value);
  return 0;
}
inline int clear(Reply* self) {
  delete std::exchange(self->lifecycle, nullptr);
  Py_CLEAR(self->notification);
  Py_CLEAR(self->value);
  return 0;
}
inline void deallocate(Reply* self) {
  auto* type = Py_TYPE(self);
  PyObject_GC_UnTrack(self);
  clear(self);
  type->tp_free(reinterpret_cast<PyObject*>(self));
  Py_DECREF(type);
}
inline bool notify(Reply* self) {
  Owned hint(PyBytes_FromStringAndSize("\1", 1));
  if(!hint) return false;
  Owned result(PyObject_CallMethod(self->notification, "send", "O", hint.get()));
  return bool(result);
}
inline PyObject* publish(Reply* self, PyObject* args) {
  PyObject* value; int failed = 0;
  if(!PyArg_ParseTuple(args, "O|p", &value, &failed) || !checked(self)) return nullptr;
  if(failed && !PyExceptionInstance_Check(value)) {
    PyErr_SetString(PyExc_TypeError, "Failure must be an exception instance");
    return nullptr;
  }
  if(!self->lifecycle->complete()) Py_RETURN_FALSE;
  self->value = Py_NewRef(value);
  self->failed = failed;
  if(!notify(self)) return nullptr;
  Py_RETURN_TRUE;
}
inline PyObject* retire(Reply* self, PyObject*) {
  if(!checked(self)) return nullptr;
  if(!self->lifecycle->waiting()) Py_RETURN_FALSE;
  (void)self->lifecycle->retire();
  if(!notify(self)) return nullptr;
  Py_RETURN_TRUE;
}
inline PyObject* read(Reply* self, PyObject*) {
  if(!checked(self)) return nullptr;
  const int code = self->lifecycle->waiting() ? 0 : self->value ? (self->failed ? 3 : 1) : 2;
  return Py_BuildValue("(iO)", code, self->value ? self->value : Py_None);
}
inline PyObject* pending(Reply* self, void*) {
  if(!checked(self)) return nullptr;
  return PyBool_FromLong(self->lifecycle->waiting());
}
inline PyMethodDef methods[] = {
  {"publish", reinterpret_cast<PyCFunction>(publish), METH_VARARGS, nullptr},
  {"retire", reinterpret_cast<PyCFunction>(retire), METH_NOARGS, nullptr},
  {"read", reinterpret_cast<PyCFunction>(read), METH_NOARGS, nullptr},
  {nullptr, nullptr, 0, nullptr}
};
inline PyGetSetDef attributes[] = {
  {const_cast<char*>("pending"), reinterpret_cast<getter>(pending), nullptr, nullptr, nullptr},
  {nullptr, nullptr, nullptr, nullptr, nullptr}
};
inline PyType_Slot slots[] = {
  {Py_tp_new, reinterpret_cast<void*>(create)}, {Py_tp_dealloc, reinterpret_cast<void*>(deallocate)},
  {Py_tp_traverse, reinterpret_cast<void*>(traverse)}, {Py_tp_clear, reinterpret_cast<void*>(clear)},
  {Py_tp_methods, methods}, {Py_tp_getset, attributes}, {0, nullptr}
};
inline PyType_Spec specification = {"_pal_shell_rpc.RetainedReply", sizeof(Reply), 0,
                                   Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC, slots};
inline int register_type(PyObject* module, char const* name = "_pal_shell_rpc.RetainedReply") {
  auto spec = specification;
  spec.name = name;
  Owned type(PyType_FromSpec(&spec));
  if(!type || PyModule_AddObjectRef(module, "RetainedReply", type.get())) return -1;
  return PyModule_AddIntConstant(module, "RETAINED_REPLY_VERSION", 1);
}
}
