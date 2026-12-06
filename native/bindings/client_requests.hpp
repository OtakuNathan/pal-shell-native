#pragma once
#include <Python.h>
#include "native/service/client_requests.hpp"
#include <memory>
#include <new>
#include <utility>

namespace shell_client {
struct PyRelease { void operator()(PyObject* value) const noexcept { Py_XDECREF(value); } };
using Owned = std::unique_ptr<PyObject, PyRelease>;
using Requests = pal::shell::service::ClientRequests<Owned>;
struct Client {
  PyObject_HEAD
  Requests* requests = nullptr;
  std::uint64_t owner_thread = 0;
};
inline Requests* checked(Client* self) {
  // The GIL permits Python reference access; it does not grant lane ownership.
  if(self->owner_thread != PyThreadState_GetID(PyThreadState_Get())) {
    PyErr_SetString(PyExc_RuntimeError, "RPC client owner must be used on its owner thread");
    return nullptr;
  }
  if(!self->requests) PyErr_SetString(PyExc_RuntimeError, "RPC client owner has been cleared");
  return self->requests;
}
inline PyObject* error(const std::exception& error) { PyErr_SetString(PyExc_RuntimeError, error.what()); return nullptr; }
inline PyObject* admission_error(Requests::Admission admission) {
  PyErr_SetString(PyExc_RuntimeError,
    admission == Requests::Admission::closed ? "RPC connection is closed" :
    admission == Requests::Admission::legacy_busy ? "RPC legacy handshake is already in flight" :
    admission == Requests::Admission::exhausted ? "RPC request identities exhausted" : "RPC in-flight request limit reached");
  return nullptr;
}
inline int done(PyObject* future) {
  Owned value(PyObject_CallMethod(future, "done", nullptr));
  return value ? PyObject_IsTrue(value.get()) : -1;
}
inline PyObject* create(PyTypeObject* type, PyObject* args, PyObject* keywords) {
  unsigned long long limit = Requests::maximum_pending, sequence = 0;
  static const char* names[] = {"capacity", "initial_sequence", nullptr};
  if(!PyArg_ParseTupleAndKeywords(args, keywords, "|KK", const_cast<char**>(names), &limit, &sequence)) return nullptr;
  if(limit > Requests::maximum_pending) { PyErr_SetString(PyExc_ValueError, "RPC capacity cannot exceed 32"); return nullptr; }
  auto* self = reinterpret_cast<Client*>(type->tp_alloc(type, 0));
  if(!self) return nullptr;
  self->requests = nullptr;
  self->owner_thread = PyThreadState_GetID(PyThreadState_Get());
  try { self->requests = new Requests(limit, sequence); }
  catch(const std::exception& exception) { Py_DECREF(self); return error(exception); }
  return reinterpret_cast<PyObject*>(self);
}
inline int traverse(Client* self, visitproc visit, void* arg) {
  Py_VISIT(Py_TYPE(self));
  if(self->requests) for(const auto& [id, entry] : self->requests->entries()) { Py_VISIT(entry.value.get()); }
  return 0;
}
inline int clear(Client* self) {
  // Detach before DECREF: weakref/finalizer reentrancy sees a retired owner.
  delete std::exchange(self->requests, nullptr);
  return 0;
}
inline void deallocate(Client* self) {
  auto* type = Py_TYPE(self);
  PyObject_GC_UnTrack(self);
  clear(self);
  type->tp_free(reinterpret_cast<PyObject*>(self));
  Py_DECREF(type);
}
inline PyObject* begin(Client* self, PyObject* args) {
  PyObject* loop; int legacy = 0;
  if(!PyArg_ParseTuple(args, "O|p", &loop, &legacy)) return nullptr;
  auto* owner = checked(self); if(!owner) return nullptr;
  auto available = owner->available(legacy != 0);
  if(available != Requests::Admission::accepted) return admission_error(available);
  Owned future(PyObject_CallMethod(loop, "create_future", nullptr));
  if(!future) return nullptr;
  try {
    const auto result = owner->begin(legacy != 0, Owned(Py_NewRef(future.get())));
    if(result.result != Requests::Admission::accepted) return admission_error(result.result);
    auto* reply = Py_BuildValue("(KKO)", static_cast<unsigned long long>(result.identity.id),
                                static_cast<unsigned long long>(result.identity.generation), future.get());
    if(!reply) (void)owner->finish(result.identity);
    return reply;
  } catch(const std::exception& exception) { return error(exception); }
}
inline PyObject* classify(Client* self, PyObject* arg) {
  auto* owner = checked(self); if(!owner) return nullptr;
  const auto id = PyLong_AsUnsignedLongLong(arg); if(PyErr_Occurred()) return nullptr;
  auto classification = owner->classify(id);
  if(classification == Requests::Classification::waiting) {
    auto* entry = owner->get(id);
    const auto identity = Requests::Identity{id, entry->generation};
    Owned future(Py_NewRef(entry->value.get()));
    auto is_done = done(future.get());
    if(is_done < 0) return nullptr;
    if(is_done) { (void)owner->complete(identity); classification = Requests::Classification::completed; }
  }
  return PyLong_FromLong(static_cast<int>(classification));
}
inline PyObject* settle(Client* self, PyObject* args) {
  unsigned long long id; PyObject* value; int exception = 0;
  if(!PyArg_ParseTuple(args, "KO|p", &id, &value, &exception)) return nullptr;
  auto* owner = checked(self); if(!owner) return nullptr;
  auto* entry = owner->get(id);
  if(!entry) Py_RETURN_FALSE;
  const auto identity = Requests::Identity{id, entry->generation};
  Owned future(Py_NewRef(entry->value.get()));
  auto is_done = done(future.get());
  if(is_done < 0) return nullptr;
  if(!owner->complete(identity) || is_done) Py_RETURN_FALSE;
  Owned result(PyObject_CallMethod(future.get(), exception ? "set_exception" : "set_result", "O", value));
  if(!result) return nullptr;
  Py_RETURN_TRUE;
}
inline PyObject* finish(Client* self, PyObject* args) {
  unsigned long long id, generation;
  if(!PyArg_ParseTuple(args, "KK", &id, &generation)) return nullptr;
  auto* owner = checked(self); if(!owner) return nullptr;
  auto value = owner->finish({id, generation});
  if(!value) Py_RETURN_FALSE;
  auto is_done = done(value->get());
  if(is_done < 0) return nullptr;
  if(!is_done) {
    Owned cancelled(PyObject_CallMethod(value->get(), "cancel", nullptr));
    if(!cancelled) return nullptr;
  }
  Py_RETURN_TRUE;
}
inline PyObject* fail_all(Client* self, PyObject* exception) {
  auto* owner = checked(self); if(!owner) return nullptr;
  owner->retire();
  const auto snapshot = owner->snapshot();
  for(std::size_t i = 0; i < snapshot.count; ++i) {
    const auto identity = snapshot.ids[i];
    auto* entry = owner->get(identity.id);
    if(!entry || entry->generation != identity.generation) continue;
    Owned future(Py_NewRef(entry->value.get()));
    auto is_done = done(future.get());
    if(is_done < 0) return nullptr;
    if(!owner->complete(identity) || is_done) continue;
    Owned result(PyObject_CallMethod(future.get(), "set_exception", "O", exception));
    if(!result) return nullptr;
  }
  Py_RETURN_NONE;
}
inline PyObject* retire(Client* self, PyObject*) {
  auto* owner = checked(self); if(!owner) return nullptr;
  owner->retire();
  Py_RETURN_NONE;
}
inline PyObject* count(Client* self, PyObject*) { return PyLong_FromSize_t(self->requests ? self->requests->count() : 0); }
inline PyObject* closed(Client* self, void*) { return PyBool_FromLong(!self->requests || self->requests->closed()); }
inline PyObject* sequence(Client* self, void*) { return PyLong_FromUnsignedLongLong(self->requests ? self->requests->sequence() : 0); }
inline PyObject* pending(Client* self, PyObject*) {
  Owned result(PyDict_New()); if(!result) return nullptr;
  if(self->requests) {
    const auto snapshot = self->requests->snapshot();
    for(std::size_t i = 0; i < snapshot.count; ++i) {
      const auto identity = snapshot.ids[i];
      auto* entry = self->requests->get(identity.id);
      if(!entry || entry->generation != identity.generation) continue;
      Owned future(Py_NewRef(entry->value.get())), key(PyLong_FromUnsignedLongLong(identity.id));
      if(!key || PyDict_SetItem(result.get(), key.get(), future.get())) return nullptr;
    }
  }
  return result.release();
}
inline PyMethodDef methods[] = {
  {"begin", reinterpret_cast<PyCFunction>(begin), METH_VARARGS, nullptr},
  {"classify", reinterpret_cast<PyCFunction>(classify), METH_O, nullptr},
  {"settle", reinterpret_cast<PyCFunction>(settle), METH_VARARGS, nullptr},
  {"finish", reinterpret_cast<PyCFunction>(finish), METH_VARARGS, nullptr},
  {"fail_all", reinterpret_cast<PyCFunction>(fail_all), METH_O, nullptr},
  {"retire", reinterpret_cast<PyCFunction>(retire), METH_NOARGS, nullptr},
  {"count", reinterpret_cast<PyCFunction>(count), METH_NOARGS, nullptr},
  {"pending", reinterpret_cast<PyCFunction>(pending), METH_NOARGS, nullptr},
  {nullptr, nullptr, 0, nullptr}
};
inline PyGetSetDef attributes[] = {
  {const_cast<char*>("closed"), reinterpret_cast<getter>(closed), nullptr, nullptr, nullptr},
  {const_cast<char*>("sequence"), reinterpret_cast<getter>(sequence), nullptr, nullptr, nullptr},
  {nullptr, nullptr, nullptr, nullptr, nullptr}
};
inline PyType_Slot slots[] = {
  {Py_tp_new, reinterpret_cast<void*>(create)}, {Py_tp_dealloc, reinterpret_cast<void*>(deallocate)},
  {Py_tp_traverse, reinterpret_cast<void*>(traverse)}, {Py_tp_clear, reinterpret_cast<void*>(clear)},
  {Py_tp_methods, methods}, {Py_tp_getset, attributes}, {0, nullptr}
};
inline PyType_Spec specification = {"_pal_shell_rpc.ClientRequests", sizeof(Client), 0, Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC, slots};
inline int register_type(PyObject* module) {
  Owned type(PyType_FromSpec(&specification));
  if(!type || PyModule_AddObjectRef(module, "ClientRequests", type.get())) return -1;
  return PyModule_AddIntConstant(module, "CLIENT_REQUEST_VERSION", 1);
}
}
