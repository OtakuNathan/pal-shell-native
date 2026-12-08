#pragma once
#include "native/bindings/python_refs.hpp"
#include "native/service/slot_transport.hpp"
#include <exception>
#include <optional>
#include <utility>

namespace shell_slot_transport {
using Owned = pal::shell::python::Owned;
using Core = pal::shell::service::SlotTransport<Owned, Owned>;
struct Owner {
  PyObject_HEAD Core* core = nullptr;
  PyObject* registry = nullptr;
  std::uint64_t owner_thread = 0;
  Owner* previous = nullptr;
  Owner* next = nullptr;
  bool pinned = false;
};
// An actual native root survives module-generation GC. It grants lifetime,
// never call/close authority. Quarantine deliberately retains this root.
inline Owner* live_owners = nullptr;
inline void pin(Owner* self) noexcept {
  if(self->pinned) return;
  Py_INCREF(self);
  self->previous = nullptr;
  self->next = live_owners;
  if(live_owners) live_owners->previous = self;
  live_owners = self;
  self->pinned = true;
}
inline void unpin(Owner* self) noexcept {
  if(!self->pinned) return;
  if(self->previous) self->previous->next = self->next;
  else live_owners = self->next;
  if(self->next) self->next->previous = self->previous;
  self->previous = self->next = nullptr;
  self->pinned = false;
  Py_DECREF(self);
}
inline Core* checked(Owner* self) {
  if(self->owner_thread != PyThreadState_GetID(PyThreadState_Get())) {
    PyErr_SetString(PyExc_RuntimeError, "Slot transport must be used on its owner thread");
    return nullptr;
  }
  if(!self->core) PyErr_SetString(PyExc_RuntimeError, "Slot transport owner has been cleared");
  return self->core;
}
inline PyObject* failure(const char* message) {
  PyErr_SetString(PyExc_RuntimeError, message);
  return nullptr;
}
struct ParsedIdentity {
  Core::Identity id{};
  bool reuse = true;
};
inline std::optional<ParsedIdentity> parse_identity(PyObject* args, bool accept_reuse = false) {
  PyObject *id, *generation;
  int reuse = 1;
  const bool parsed = accept_reuse ? PyArg_ParseTuple(args, "OO|p", &id, &generation, &reuse) : PyArg_ParseTuple(args, "OO", &id, &generation);
  if(!parsed) return std::nullopt;
  ParsedIdentity out{};
  out.id.id = PyLong_AsUnsignedLongLong(id);
  if(PyErr_Occurred()) return std::nullopt;
  out.id.generation = PyLong_AsUnsignedLongLong(generation);
  if(PyErr_Occurred()) return std::nullopt;
  out.reuse = reuse != 0;
  return out;
}
inline PyObject* create(PyTypeObject* type, PyObject* args, PyObject* keywords) {
  static const char* names[] = {nullptr};
  if(!PyArg_ParseTupleAndKeywords(args, keywords, "", const_cast<char**>(names))) return nullptr;
  auto* self = reinterpret_cast<Owner*>(type->tp_alloc(type, 0));
  if(!self) return nullptr;
  self->core = nullptr;
  self->registry = nullptr;
  self->previous = self->next = nullptr;
  self->pinned = false;
  self->owner_thread = PyThreadState_GetID(PyThreadState_Get());
  auto* module = PyType_GetModule(type);
  if(!module) {
    Py_DECREF(self);
    return nullptr;
  }
  self->registry = PyObject_GetAttrString(module, "_slot_transports");
  if(!self->registry) {
    Py_DECREF(self);
    return nullptr;
  }
  self->core = new(std::nothrow) Core;
  if(!self->core) {
    Py_DECREF(self);
    return PyErr_NoMemory();
  }
  return reinterpret_cast<PyObject*>(self);
}
inline int traverse(Owner* self, visitproc visit, void* arg) {
  Py_VISIT(Py_TYPE(self));
  Py_VISIT(self->registry);
  if(self->core) {
    if(auto* resource = self->core->resource()) Py_VISIT(resource->get());
    for(const auto& [id, capability] : self->core->capabilities()) Py_VISIT(capability.actor.get());
  }
  return 0;
}
inline int clear(Owner* self) {
  delete std::exchange(self->core, nullptr);
  Py_CLEAR(self->registry);
  return 0;
}
inline void deallocate(Owner* self) {
  auto* type = Py_TYPE(self);
  PyObject_GC_UnTrack(self);
  clear(self);
  type->tp_free(reinterpret_cast<PyObject*>(self));
  Py_DECREF(type);
}
inline PyObject* publish(Owner* self, PyObject* resource) {
  auto* core = checked(self);
  if(!core) return nullptr;
  if(resource == Py_None || !core->publishable()) return failure("Slot transport generation is not publishable");
  // Like the original fd registry, this root pins the entire open/quarantined
  // resource graph. Publish the root before committing resource ownership.
  if(PyDict_SetItem(self->registry, reinterpret_cast<PyObject*>(self), reinterpret_cast<PyObject*>(self))) return nullptr;
  pin(self);
  (void)core->publish(Owned(Py_NewRef(resource)));
  Py_RETURN_NONE;
}
inline PyObject* acquire(Owner* self, PyObject* actor) {
  auto* core = checked(self);
  if(!core) return nullptr;
  if(core->available() != Core::Admission::accepted) return failure("Transport admission changed before sending the request");
  try {
    const auto result = core->acquire(Owned(Py_NewRef(actor)));
    auto* reply = Py_BuildValue("(KK)", static_cast<unsigned long long>(result.identity.id), static_cast<unsigned long long>(result.identity.generation));
    if(!reply) (void)core->release(result.identity, true);
    return reply;
  } catch(const std::exception& error) { return failure(error.what()); }
}
inline PyObject* begin(Owner* self, PyObject* args) {
  auto* core = checked(self);
  if(!core) return nullptr;
  auto parsed = parse_identity(args);
  if(!parsed) return nullptr;
  const auto* resource = core->begin(parsed->id);
  return resource ? Py_NewRef(resource->get()) : failure("Transport capability is stale or revoked");
}
inline PyObject* end(Owner* self, PyObject* args) {
  auto* core = checked(self);
  if(!core) return nullptr;
  auto parsed = parse_identity(args);
  if(!parsed) return nullptr;
  return PyBool_FromLong(core->end(parsed->id));
}
inline PyObject* release(Owner* self, PyObject* args) {
  auto* core = checked(self);
  if(!core) return nullptr;
  auto parsed = parse_identity(args, true);
  if(!parsed) return nullptr;
  const auto result = core->release(parsed->id, parsed->reuse);
  return PyLong_FromLong(result.close_claimed ? 2 : result.removed ? 1 : 0);
}
inline PyObject* force(Owner* self, PyObject* arg) {
  auto* core = checked(self);
  if(!core) return nullptr;
  const auto generation = PyLong_AsUnsignedLongLong(arg);
  if(PyErr_Occurred()) return nullptr;
  return PyBool_FromLong(core->force(generation));
}
inline PyObject* interrupts(Owner* self, PyObject*) {
  auto* core = checked(self);
  if(!core) return nullptr;
  const auto snapshot = core->interrupts();
  Owned result(PyList_New(snapshot.count));
  if(!result) return nullptr;
  for(std::size_t i = 0; i < snapshot.count; ++i) {
    auto* actor = core->actor(snapshot.ids[i]);
    PyList_SET_ITEM(result.get(), i, Py_NewRef(actor->get()));
  }
  // Allocation failure above can retry without losing notification identities.
  for(std::size_t i = 0; i < snapshot.count; ++i) core->acknowledge_interrupt(snapshot.ids[i]);
  return result.release();
}
inline PyObject* inflight(Owner* self, PyObject* arg) {
  auto* core = checked(self);
  if(!core) return nullptr;
  const auto generation = PyLong_AsUnsignedLongLong(arg);
  if(PyErr_Occurred()) return nullptr;
  return PyLong_FromSize_t(core->inflight(generation));
}
inline PyObject* start_close(Owner* self, PyObject* arg) {
  auto* core = checked(self);
  if(!core) return nullptr;
  const auto generation = PyLong_AsUnsignedLongLong(arg);
  if(PyErr_Occurred()) return nullptr;
  const auto* resource = core->start_close(generation);
  return resource ? Py_NewRef(resource->get()) : failure("Transport physical close has no authority or calls remain active");
}
inline PyObject* settle(Owner* self, PyObject* args) {
  auto* core = checked(self);
  if(!core) return nullptr;
  PyObject* value;
  int detached;
  if(!PyArg_ParseTuple(args, "Op", &value, &detached)) return nullptr;
  const auto generation = PyLong_AsUnsignedLongLong(value);
  if(PyErr_Occurred()) return nullptr;
  const auto accepted = core->settle(generation, detached != 0);
  if(accepted && core->state() == Core::State::Closed && core->generation() == generation) {
    if(PyDict_DelItem(self->registry, reinterpret_cast<PyObject*>(self))) {
      if(!PyErr_ExceptionMatches(PyExc_KeyError)) return nullptr;
      PyErr_Clear();
    }
    unpin(self);
  }
  return PyBool_FromLong(accepted);
}
inline PyObject* detach(Owner* self, PyObject*) {
  auto* core = checked(self);
  if(!core) return nullptr;
  core->detach();
  Py_RETURN_NONE;
}
inline PyObject* connection(Owner* self, void*) {
  auto* core = checked(self);
  if(!core) return nullptr;
  const auto* resource = core->resource();
  return Py_NewRef(resource ? resource->get() : Py_None);
}
inline PyObject* generation(Owner* self, void*) {
  auto* core = checked(self);
  return core ? PyLong_FromUnsignedLongLong(core->generation()) : nullptr;
}
inline PyObject* detached(Owner* self, void*) {
  auto* core = checked(self);
  return core ? PyBool_FromLong(core->detached()) : nullptr;
}
inline PyObject* count(Owner* self, void*) {
  auto* core = checked(self);
  return core ? PyLong_FromSize_t(core->count()) : nullptr;
}
inline PyObject* state(Owner* self, void*) {
  auto* core = checked(self);
  if(!core) return nullptr;
  const char* name = nullptr;
  switch(core->state()) {
  case Core::State::Closed:
    name = "Closed";
    break;
  case Core::State::Open:
    name = "Open";
    break;
  case Core::State::Retiring:
    name = "Retiring";
    break;
  case Core::State::Closing:
    name = "Closing";
    break;
  case Core::State::Revoking:
    name = "Revoking";
    break;
  case Core::State::Joining:
    name = "Joining";
    break;
  case Core::State::Quarantined:
    name = "Quarantined";
    break;
  }
  return PyUnicode_FromString(name);
}
inline PyMethodDef methods[] = {{"publish", reinterpret_cast<PyCFunction>(publish), METH_O, nullptr},
                                {"acquire", reinterpret_cast<PyCFunction>(acquire), METH_O, nullptr},
                                {"begin", reinterpret_cast<PyCFunction>(begin), METH_VARARGS, nullptr},
                                {"end", reinterpret_cast<PyCFunction>(end), METH_VARARGS, nullptr},
                                {"release", reinterpret_cast<PyCFunction>(release), METH_VARARGS, nullptr},
                                {"force", reinterpret_cast<PyCFunction>(force), METH_O, nullptr},
                                {"interrupts", reinterpret_cast<PyCFunction>(interrupts), METH_NOARGS, nullptr},
                                {"inflight", reinterpret_cast<PyCFunction>(inflight), METH_O, nullptr},
                                {"start_close", reinterpret_cast<PyCFunction>(start_close), METH_O, nullptr},
                                {"settle", reinterpret_cast<PyCFunction>(settle), METH_VARARGS, nullptr},
                                {"detach", reinterpret_cast<PyCFunction>(detach), METH_NOARGS, nullptr},
                                {nullptr, nullptr, 0, nullptr}};
inline PyGetSetDef attributes[] = {{const_cast<char*>("connection"), reinterpret_cast<getter>(connection), nullptr, nullptr, nullptr},
                                   {const_cast<char*>("generation"), reinterpret_cast<getter>(generation), nullptr, nullptr, nullptr},
                                   {const_cast<char*>("detached"), reinterpret_cast<getter>(detached), nullptr, nullptr, nullptr},
                                   {const_cast<char*>("count"), reinterpret_cast<getter>(count), nullptr, nullptr, nullptr},
                                   {const_cast<char*>("state"), reinterpret_cast<getter>(state), nullptr, nullptr, nullptr},
                                   {nullptr, nullptr, nullptr, nullptr, nullptr}};
inline PyType_Slot slots[] = {{Py_tp_new, reinterpret_cast<void*>(create)},
                              {Py_tp_dealloc, reinterpret_cast<void*>(deallocate)},
                              {Py_tp_traverse, reinterpret_cast<void*>(traverse)},
                              {Py_tp_clear, reinterpret_cast<void*>(clear)},
                              {Py_tp_methods, methods},
                              {Py_tp_getset, attributes},
                              {0, nullptr}};
inline PyType_Spec specification = {"_pal_shell_host.SlotTransport", sizeof(Owner), 0, Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC, slots};
inline int register_type(PyObject* module) {
  Owned registry(PyDict_New());
  if(!registry || PyModule_AddObjectRef(module, "_slot_transports", registry.get())) return -1;
  Owned type(PyType_FromModuleAndSpec(module, &specification, nullptr));
  if(!type || PyModule_AddObjectRef(module, "SlotTransport", type.get())) return -1;
  return PyModule_AddIntConstant(module, "SLOT_TRANSPORT_VERSION", 1);
}
}
