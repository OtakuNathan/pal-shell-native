// Native host owners. HostRecovery embeds FF/uv on the callback thread;
// actual host callbacks are dispatched by the owning Python boundary.
#include "native/bindings/host_recovery.hpp"
#include "native/bindings/output_cache.hpp"
#include "native/bindings/lifecycle_reply.hpp"
#include "native/service/remote_gate.hpp"
#include "native/service/route_registry.hpp"
#include "native/service/slot_requests.hpp"
#include "native/bindings/observation_ledger.hpp"
#include "native/bindings/slot_transport.hpp"
#include "native/contract/receipt.hpp"
#include <cstdint>
#include <stdexcept>
namespace portal::pal_shell {
using id_t = std::uint64_t;
using SlotOwner = ::pal::shell::service::SlotRequests;
struct ScopeCreated {
  int result;
  id_t id;
  SlotOwner* owner;
};
struct ScopeIds {
  std::vector<id_t> values;
};
struct ScopeView {
  std::vector<std::string> operations;
  std::vector<SlotOwner::Session> sessions;
};
class SlotRequests {
  SlotOwner owner_;

public:
  SlotRequests(id_t capacity, id_t queue_limit) : owner_(capacity, queue_limit) {}
  ScopeCreated begin(std::string operation, bool guarded) {
    const auto result = owner_.begin(std::move(operation), guarded);
    return {static_cast<int>(result.result), result.id, &owner_};
  }
  bool claim_session(id_t id, std::string epoch, bool present, id_t session) {
    return owner_.claim_session(id, present ? SlotOwner::Epoch{std::move(epoch)} : std::nullopt, session);
  }
  int admit(id_t id) { return static_cast<int>(owner_.admit(id)); }
  bool acknowledge(id_t id) { return owner_.acknowledge(id); }
  id_t cancel_permit(id_t id) { return owner_.cancel_permit(id); }
  id_t finish(id_t id) { return owner_.finish(id); }
  ScopeIds close() { return {owner_.close()}; }
  id_t active() const { return owner_.active(); }
  id_t count() const { return owner_.count(); }
  bool closed() const { return owner_.closed(); }
  id_t capacity() const { return owner_.capacity(); }
  void set_capacity(id_t value) { owner_.capacity(value); }
  id_t queue_limit() const { return owner_.queue_limit(); }
  void set_queue_limit(id_t value) { owner_.queue_limit(value); }
  ScopeIds queued() const { return {{owner_.queued().begin(), owner_.queued().end()}}; }
  int state(id_t id) const {
    auto state = owner_.state(id);
    return state ? static_cast<int>(*state) : -1;
  }
  ScopeView view() const {
    ScopeView view;
    for(const auto& [operation, id] : owner_.operations()) view.operations.push_back(operation);
    for(const auto& [session, id] : owner_.sessions()) view.sessions.push_back(session);
    return view;
  }
};
using RouteOwner = ::pal::shell::service::RouteRegistry;
struct RouteIndex {
  bool sessions;
  std::vector<std::pair<std::string, id_t>> entries;
};
struct EpochView {
  std::map<id_t, RouteOwner::Frontier> workers;
  std::map<id_t, std::set<std::string, std::less<>>> retired;
};
struct CursorView {
  std::map<std::pair<id_t, std::string>, id_t> entries;
};
class RouteRegistry {
  RouteOwner owner_;
  RouteOwner::Ticket& record(id_t id) {
    auto* value = owner_.get(id);
    if(!value) throw std::invalid_argument("retired route handle");
    return *value;
  }

public:
  explicit RouteRegistry(bool) {}
  id_t create(id_t target, std::string epoch, std::string operation, std::string origin, std::string kind) {
    RouteOwner::Ticket value;
    value.target = target;
    value.epoch = std::move(epoch);
    value.operation = std::move(operation);
    value.origin = std::move(origin);
    value.kind = std::move(kind);
    auto id = owner_.create(std::move(value));
    if(!id) throw std::runtime_error("route handles exhausted");
    return id;
  }
  void retain(id_t id) {
    if(!owner_.retain(id)) throw std::invalid_argument("invalid route handle");
  }
  void release(id_t id) { owner_.release(id); }
  id_t count() const { return owner_.count(); }
  std::string read_text(id_t id, std::string field) {
    auto& r = record(id);
    if(field == "epoch") return r.epoch;
    if(field == "operation_id") return r.operation;
    if(field == "origin_turn") return r.origin;
    if(field == "output_id") return r.output;
    if(field == "kind") return r.kind;
    if(field == "binding") return r.binding;
    if(field == "target_name") return r.name;
    if(field == "latest_result") return r.latest;
    throw std::invalid_argument("unknown route text field");
  }
  void write_text(id_t id, std::string field, std::string value) {
    auto& r = record(id);
    if(field == "epoch") r.epoch = std::move(value);
    else if(field == "output_id") r.output = std::move(value);
    else if(field == "binding") r.binding = std::move(value);
    else if(field == "target_name") r.name = std::move(value);
    else if(field == "latest_result") r.latest = std::move(value);
    else throw std::invalid_argument("immutable or unknown route text field");
  }
  id_t read_number(id_t id, std::string field) {
    auto& r = record(id);
    if(field == "target") return r.target;
    if(field == "native_id") return r.native;
    if(field == "public_id") return r.public_id;
    throw std::invalid_argument("unknown route numeric field");
  }
  void write_number(id_t id, std::string field, id_t value) {
    auto& r = record(id);
    if(field == "native_id") r.native = value;
    else if(field == "public_id") r.public_id = value;
    else throw std::invalid_argument("immutable or unknown route numeric field");
  }
  id_t lookup(bool sessions, id_t session, std::string operation) const {
    return sessions ? owner_.lookup_session(session) : owner_.lookup_operation(operation);
  }
  void bind(bool sessions, id_t session, std::string operation, id_t id) {
    const auto ok = sessions ? owner_.bind_session(session, id) : owner_.bind_operation(std::move(operation), id);
    if(!ok) throw std::invalid_argument("invalid route index handle");
  }
  id_t detach(bool sessions, id_t session, std::string operation) { return sessions ? owner_.detach_session(session) : owner_.detach_operation(operation); }
  id_t index_count(bool sessions) const { return sessions ? owner_.sessions().size() : owner_.operations().size(); }
  bool same_epoch(id_t id, std::string epoch) const { return owner_.same_epoch(id, epoch); }
  RouteIndex index(bool sessions) const {
    struct Item {
      id_t order;
      std::string key;
      id_t handle;
    };
    std::vector<Item> ordered;
    if(sessions)
      for(const auto& [key, value] : owner_.sessions()) ordered.push_back({value.order, std::to_string(key), value.handle});
    else
      for(const auto& [key, value] : owner_.operations()) ordered.push_back({value.order, key, value.handle});
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) { return a.order < b.order; });
    RouteIndex result{sessions, {}};
    for(auto& item : ordered) result.entries.emplace_back(std::move(item.key), item.handle);
    return result;
  }
  id_t allocate(bool public_id) {
    auto id = public_id ? owner_.allocate_public() : owner_.allocate_rpc();
    if(!id) throw std::runtime_error("route identity exhausted");
    return id;
  }
  void observe_epoch(id_t target, std::string epoch, id_t sequence) { owner_.observe_epoch(target, std::move(epoch), sequence); }
  void reject_epoch(id_t target, std::string epoch, id_t sequence) { owner_.reject_epoch(target, epoch, sequence); }
  EpochView epochs() const { return {owner_.workers(), owner_.retired()}; }
  id_t cursor(id_t target, std::string epoch) const { return owner_.cursor(target, epoch); }
  void set_cursor(id_t target, std::string epoch, id_t value) { owner_.cursor(target, std::move(epoch), value); }
  CursorView cursors() const { return {owner_.cursors()}; }
  void clear_cursors() { owner_.clear_cursors(); }
};
using GateOwner = ::pal::shell::service::RemoteGate;
struct GateRequest {
  GateOwner::Record record;
  GateOwner::Snapshot snapshot;
  GateOwner::Event event = GateOwner::Event::missing;
  bool has_snapshot = false, complete = false, control = false;
};
using GateStatus = GateOwner::Status;
struct GateReply {
  GateOwner::Error error;
  bool created;
};
struct GateView {
  std::map<std::string, GateOwner::Record, std::less<>> operations;
  std::map<std::string, GateOwner::Epoch, std::less<>> retired;
  GateOwner::Epoch epoch;
};
class RemoteGate {
  GateOwner owner_;

public:
  explicit RemoteGate(id_t) {}
  GateReply apply(std::string action, GateRequest request) {
    auto& r = request.record;
    if(action == "claim") {
      auto receipt = owner_.claim(std::move(r), request.control);
      return {receipt.error, receipt.created};
    }
    if(action == "sign") {
      auto receipt = owner_.sign(r.operation, r.epoch);
      return {receipt.error, receipt.created};
    }
    auto error = GateOwner::Error::none;
    if(action == "restore") owner_.restore(std::move(r));
    else if(action == "connected") owner_.connected(std::move(r.epoch));
    else if(action == "bind") error = owner_.bind(r.operation, r.epoch);
    else if(action == "failed") error = owner_.failed(r.operation, request.event == GateOwner::Event::not_started, r.epoch);
    else if(action == "cancel") owner_.advance(r.operation, GateOwner::Event::cancel_unsigned);
    else if(action == "query_failed" || action == "reconcile") owner_.reconcile(r.operation, r.epoch, action == "reconcile");
    else if(action == "snapshot") owner_.snapshot(request.snapshot, r.epoch);
    else if(action == "result") error = owner_.result(r.operation, r.epoch, request.event, request.has_snapshot, std::move(request.snapshot), request.complete);
    else if(action == "release") owner_.release(r.output, r.epoch);
    else throw std::invalid_argument("unknown remote gate action");
    return {error, false};
  }
  GateStatus status() const { return owner_.status(); }
  GateView view() const { return {owner_.operations(), owner_.retired(), owner_.epoch()}; }
  bool busy(std::string epoch, bool present, id_t session) const { return owner_.busy(present ? GateOwner::Epoch{std::move(epoch)} : std::nullopt, session); }
  std::string reduce(std::string kind, bool hold, std::string phase, std::string event) const {
    namespace domain = ::pal::shell::domain::remote;
    auto k = domain::parse_kind(kind);
    auto p = domain::parse_phase(phase);
    auto e = domain::parse_event(event);
    if(!k || !p || !e || !domain::valid(*k, *p)) throw std::invalid_argument("invalid remote reducer input");
    return std::string(domain::name(domain::advance(*k, hold, *p, *e)));
  }
};
}
#define PORTAL_IMPORT_DEF "host_import.def"
#define PORTAL_EXPORT_DEF "host_export.def"
#include "portal/portal.h"
#include "portal/backends/python.h"
#include "native/bindings/observation_ledger_reply.hpp"
#include "native/bindings/observation_snapshot.hpp"
#include "native/bindings/session_policy.hpp"
#include "native/bindings/pending_output.hpp"
namespace portal {
template <> struct py_backend::converter<pal_shell::id_t> {
  static PyObject* to(context_t&, pal_shell::id_t value) { return PyLong_FromUnsignedLongLong(value); }
  static optional<pal_shell::id_t> from(context_t&, PyObject* value) {
    if(!PyLong_CheckExact(value)) return {};
    auto converted = PyLong_AsUnsignedLongLong(value);
    if(PyErr_Occurred()) {
      PyErr_Clear();
      return {};
    }
    return optional<pal_shell::id_t>(converted);
  }
};
template <> struct py_backend::converter<bool> {
  static PyObject* to(context_t&, bool value) { return PyBool_FromLong(value); }
  static optional<bool> from(context_t&, PyObject* value) {
    if(!PyBool_Check(value)) return {};
    return optional<bool>(value == Py_True);
  }
};
// Dict decoding is confined to the CPython boundary; the owner stores typed values.
namespace remote_gate_py {
inline PyObject* field(PyObject* object, const char* key) { return PyDict_GetItemString(object, key); }
inline std::string string(PyObject* value, std::string fallback = {}) {
  if(!value || value == Py_None) return fallback;
  if(!PyUnicode_Check(value)) throw std::invalid_argument("remote gate expected a string");
  Py_ssize_t length = 0;
  auto bytes = PyUnicode_AsUTF8AndSize(value, &length);
  if(!bytes) throw std::runtime_error("remote gate string decode failed");
  return {bytes, static_cast<std::size_t>(length)};
}
inline bool truth(PyObject* value) {
  if(!value) return false;
  const auto result = PyObject_IsTrue(value);
  if(result < 0) throw std::invalid_argument("remote gate invalid truth value");
  return result != 0;
}
inline pal_shell::GateOwner::Epoch epoch(PyObject* value) {
  if(!value || value == Py_None) return std::nullopt;
  return string(value);
}
inline std::uint64_t number(PyObject* value) {
  if(!value) return 0;
  if(!PyLong_CheckExact(value)) throw std::invalid_argument("remote gate expected session ID");
  auto result = PyLong_AsUnsignedLongLong(value);
  if(PyErr_Occurred()) throw std::invalid_argument("remote gate invalid session ID");
  return result;
}
inline pal_shell::GateOwner::Snapshot snapshot(PyObject* value, const pal_shell::GateOwner::Epoch& default_epoch) {
  using Owner = pal_shell::GateOwner;
  Owner::Snapshot result;
  result.epoch = field(value, "runtime_epoch") ? epoch(field(value, "runtime_epoch")) : default_epoch;
  result.operation = string(field(value, "execution_id"));
  auto output = field(value, "output_id");
  result.output = truth(output) ? string(output) : std::string{};
  result.session = number(field(value, "session_id"));
  auto status = string(field(value, "status"));
  auto process = ::pal::shell::contract::parse_process_status(status);
  if(status == "accepted") result.event = Owner::Event::accepted;
  else if(process && ::pal::shell::contract::terminal(*process)) result.event = result.output.empty() ? Owner::Event::terminal_empty : Owner::Event::terminal;
  else if((status == "running" || status == "terminating") && !result.output.empty()) result.event = Owner::Event::running;
  return result;
}
inline void put(PyObject* dict, const char* key, PyObject* value) {
  py_backend::object_ref owned(value, py_backend::ref_policy::owned);
  if(!owned || PyDict_SetItemString(dict, key, owned.get())) throw std::runtime_error("remote gate view allocation failed");
}
inline PyObject* text(std::string_view value) { return PyUnicode_DecodeUTF8(value.data(), value.size(), "strict"); }
inline PyObject* epoch_value(const pal_shell::GateOwner::Epoch& value) { return value ? text(*value) : Py_NewRef(Py_None); }
}
template <> struct py_backend::converter<pal_shell::GateRequest> {
  static optional<pal_shell::GateRequest> from(context_t&, PyObject* value) {
    if(!PyDict_Check(value)) return {};
    using namespace remote_gate_py;
    using Owner = pal_shell::GateOwner;
    namespace domain = ::pal::shell::domain::remote;
    pal_shell::GateRequest request;
    auto& r = request.record;
    r.operation = string(field(value, "operation_id"));
    r.epoch = epoch(field(value, "epoch"));
    r.session = number(field(value, "session_id"));
    r.output = string(field(value, "output_id"));
    r.hold = truth(field(value, "hold_output"));
    r.control = truth(field(value, "control"));
    auto kind = string(field(value, "kind"));
    if(kind.empty()) kind = truth(field(value, "control")) ? "control" : field(value, "unsigned") ? "privileged" : "execution";
    auto parsed = domain::parse_kind(kind);
    if(!parsed) throw std::invalid_argument("invalid remote operation kind");
    r.kind = *parsed;
    request.control = truth(field(value, "claim_control"));
    auto phase = string(field(value, "state"), "absent");
    bool is_privileged = r.kind == Owner::Kind::privileged || r.kind == Owner::Kind::shutdown;
    bool is_unsigned = truth(field(value, "unsigned"));
    r.restore_unsigned = is_unsigned;
    if(is_privileged && phase == "submitting") phase = is_unsigned ? "preparing" : "signing";
    if(phase == "awaiting_approval") phase = is_unsigned ? "prepared" : "signing";
    if(is_privileged && phase == "unknown" && is_unsigned) phase = "unsigned_unknown";
    auto p = domain::parse_phase(phase);
    if(!p) throw std::invalid_argument("invalid remote operation phase");
    r.phase = *p;
    request.event = string(field(value, "effect")) == "not_started" ? Owner::Event::not_started : Owner::Event::lost;
    if(auto result = field(value, "snapshot"); result && PyDict_Check(result)) {
      request.snapshot = snapshot(result, r.epoch);
      auto id = string(field(value, "snapshot_operation"));
      if(!id.empty()) request.snapshot.operation = std::move(id);
    }
    if(auto response = field(value, "response"); response && PyDict_Check(response)) {
      auto result = field(response, "result");
      auto state = string(field(response, "state"));
      request.complete = state == "complete";
      request.snapshot.epoch = r.epoch;
      // Even an error/pending response with foreign result epoch is ignored.
      if(result && PyDict_Check(result) && truth(result)) request.snapshot = snapshot(result, r.epoch);
      if(auto error = field(response, "error"); truth(error)) {
        request.event = PyDict_Check(error) && string(field(error, "effect")) == "not_started" ? Owner::Event::not_started : Owner::Event::lost;
      } else if(state == "approval_required") request.event = Owner::Event::approval;
      else if(state == "pending") request.event = Owner::Event::pending;
      else if(result && PyDict_Check(result) && truth(field(result, "status"))) request.has_snapshot = true;
      else request.event = Owner::Event::missing;
      // Track epoch evidence independently of whether status is present.
    }
    return optional<pal_shell::GateRequest>(std::move(request));
  }
};
template <> struct py_backend::converter<pal_shell::GateReply> {
  static PyObject* to(context_t&, const pal_shell::GateReply& value) {
    return Py_BuildValue("(iO)", static_cast<int>(value.error), value.created ? Py_True : Py_False);
  }
};
template <> struct py_backend::converter<pal_shell::GateStatus> {
  static PyObject* to(context_t&, const pal_shell::GateStatus& value) {
    using namespace remote_gate_py;
    py_backend::object_ref result(PyDict_New(), py_backend::ref_policy::owned);
    py_backend::object_ref reasons(PyList_New(value.reasons.size()), py_backend::ref_policy::owned);
    if(!result || !reasons) throw std::runtime_error("remote gate status allocation failed");
    for(std::size_t i = 0; i < value.reasons.size(); ++i) {
      auto reason = text(value.reasons[i]);
      if(!reason) throw std::runtime_error("remote gate status allocation failed");
      PyList_SET_ITEM(reasons.get(), i, reason);
    }
    put(result.get(), "blocked", Py_NewRef(Py_False));
    put(result.get(), "has_work", PyBool_FromLong(value.has_work));
    put(result.get(), "reasons", reasons.release());
    return result.release();
  }
};
template <> struct py_backend::converter<pal_shell::GateView> {
  static PyObject* to(context_t&, const pal_shell::GateView& view) {
    using namespace remote_gate_py;
    namespace domain = ::pal::shell::domain::remote;
    py_backend::object_ref result(PyDict_New(), py_backend::ref_policy::owned);
    py_backend::object_ref operations(PyDict_New(), py_backend::ref_policy::owned);
    py_backend::object_ref retired(PyDict_New(), py_backend::ref_policy::owned);
    if(!result || !operations || !retired) throw std::runtime_error("remote gate view allocation failed");
    for(const auto& [id, record] : view.operations) {
      py_backend::object_ref item(PyDict_New(), py_backend::ref_policy::owned);
      if(!item) throw std::runtime_error("remote gate record allocation failed");
      put(item.get(), "operation_id", text(id));
      put(item.get(), "epoch", epoch_value(record.epoch));
      put(item.get(), "kind", text(domain::name(record.kind)));
      put(item.get(), "state", text(domain::public_phase(record.phase)));
      put(item.get(), "session_id", PyLong_FromUnsignedLongLong(record.session));
      put(item.get(), "output_id", text(record.output));
      put(item.get(), "hold_output", PyBool_FromLong(record.hold));
      put(item.get(), "control", PyBool_FromLong(record.control));
      if(record.kind == pal_shell::GateOwner::Kind::privileged || record.kind == pal_shell::GateOwner::Kind::shutdown)
        put(item.get(), "unsigned", PyBool_FromLong(domain::unsigned_phase(record.phase)));
      if(PyDict_SetItemString(operations.get(), id.c_str(), item.get())) throw std::runtime_error("remote gate view allocation failed");
    }
    for(const auto& [id, epoch] : view.retired) put(retired.get(), id.c_str(), epoch_value(epoch));
    put(result.get(), "operations", operations.release());
    put(result.get(), "retired", retired.release());
    put(result.get(), "epoch", epoch_value(view.epoch));
    return result.release();
  }
};
template <> struct py_backend::converter<pal_shell::RouteIndex> {
  static PyObject* to(context_t&, const pal_shell::RouteIndex& value) {
    using namespace remote_gate_py;
    py_backend::object_ref result(PyList_New(value.entries.size()), py_backend::ref_policy::owned);
    if(!result) throw std::runtime_error("route index allocation failed");
    for(std::size_t i = 0; i < value.entries.size(); ++i) {
      const auto& [key, id] = value.entries[i];
      py_backend::object_ref native_key(value.sessions ? PyLong_FromString(key.c_str(), nullptr, 10) : text(key), py_backend::ref_policy::owned);
      if(!native_key) throw std::runtime_error("route key allocation failed");
      auto item = Py_BuildValue("(OK)", native_key.get(), static_cast<unsigned long long>(id));
      if(!item) throw std::runtime_error("route index allocation failed");
      PyList_SET_ITEM(result.get(), i, item);
    }
    return result.release();
  }
};
template <> struct py_backend::converter<pal_shell::EpochView> {
  static PyObject* to(context_t&, const pal_shell::EpochView& value) {
    using namespace remote_gate_py;
    py_backend::object_ref workers(PyDict_New(), py_backend::ref_policy::owned), retired(PyDict_New(), py_backend::ref_policy::owned);
    if(!workers || !retired) throw std::runtime_error("epoch view allocation failed");
    for(const auto& [target, frontier] : value.workers) {
      py_backend::object_ref key(PyLong_FromUnsignedLongLong(target), py_backend::ref_policy::owned);
      py_backend::object_ref epoch(epoch_value(frontier.epoch), py_backend::ref_policy::owned);
      py_backend::object_ref item(epoch ? Py_BuildValue("(KO)", static_cast<unsigned long long>(frontier.sequence), epoch.get()) : nullptr,
                                  py_backend::ref_policy::owned);
      if(!key || !item || PyDict_SetItem(workers.get(), key.get(), item.get())) throw std::runtime_error("epoch view allocation failed");
    }
    for(const auto& [target, epochs] : value.retired) {
      py_backend::object_ref key(PyLong_FromUnsignedLongLong(target), py_backend::ref_policy::owned);
      py_backend::object_ref values(PySet_New(nullptr), py_backend::ref_policy::owned);
      if(!key || !values) throw std::runtime_error("epoch view allocation failed");
      for(const auto& epoch : epochs) {
        py_backend::object_ref item(text(epoch), py_backend::ref_policy::owned);
        if(!item || PySet_Add(values.get(), item.get())) throw std::runtime_error("epoch view allocation failed");
      }
      if(PyDict_SetItem(retired.get(), key.get(), values.get())) throw std::runtime_error("epoch view allocation failed");
    }
    return Py_BuildValue("(OO)", workers.get(), retired.get());
  }
};
template <> struct py_backend::converter<pal_shell::CursorView> {
  static PyObject* to(context_t&, const pal_shell::CursorView& value) {
    using namespace remote_gate_py;
    py_backend::object_ref result(PyDict_New(), py_backend::ref_policy::owned);
    if(!result) throw std::runtime_error("cursor view allocation failed");
    for(const auto& [identity, cursor] : value.entries) {
      py_backend::object_ref epoch(text(identity.second), py_backend::ref_policy::owned);
      py_backend::object_ref key(epoch ? Py_BuildValue("(KO)", static_cast<unsigned long long>(identity.first), epoch.get()) : nullptr,
                                 py_backend::ref_policy::owned);
      py_backend::object_ref item(PyLong_FromUnsignedLongLong(cursor), py_backend::ref_policy::owned);
      if(!key || !item || PyDict_SetItem(result.get(), key.get(), item.get())) throw std::runtime_error("cursor view allocation failed");
    }
    return result.release();
  }
};
template <> struct py_backend::converter<pal_shell::ScopeCreated> {
  static PyObject* to(context_t&, const pal_shell::ScopeCreated& value) {
    auto* result = Py_BuildValue("(iK)", value.result, static_cast<unsigned long long>(value.id));
    if(!result && value.id) (void)value.owner->finish(value.id);
    return result;
  }
};
template <> struct py_backend::converter<pal_shell::ScopeIds> {
  static PyObject* to(context_t&, const pal_shell::ScopeIds& value) {
    py_backend::object_ref list(PyList_New(value.values.size()), py_backend::ref_policy::owned);
    if(!list) throw std::runtime_error("scope list allocation failed");
    for(std::size_t i = 0; i < value.values.size(); ++i) {
      auto item = PyLong_FromUnsignedLongLong(value.values[i]);
      if(!item) throw std::runtime_error("scope ID allocation failed");
      PyList_SET_ITEM(list.get(), i, item);
    }
    return list.release();
  }
};
template <> struct py_backend::converter<pal_shell::ScopeView> {
  static PyObject* to(context_t&, const pal_shell::ScopeView& value) {
    using namespace remote_gate_py;
    py_backend::object_ref operations(PyList_New(value.operations.size()), py_backend::ref_policy::owned);
    py_backend::object_ref sessions(PyList_New(value.sessions.size()), py_backend::ref_policy::owned);
    if(!operations || !sessions) throw std::runtime_error("scope view allocation failed");
    for(std::size_t i = 0; i < value.operations.size(); ++i) {
      auto item = text(value.operations[i]);
      if(!item) throw std::runtime_error("scope operation allocation failed");
      PyList_SET_ITEM(operations.get(), i, item);
    }
    for(std::size_t i = 0; i < value.sessions.size(); ++i) {
      const auto& [epoch, session] = value.sessions[i];
      py_backend::object_ref key(epoch_value(epoch), py_backend::ref_policy::owned);
      auto item = key ? Py_BuildValue("(OK)", key.get(), static_cast<unsigned long long>(session)) : nullptr;
      if(!item) throw std::runtime_error("scope session allocation failed");
      PyList_SET_ITEM(sessions.get(), i, item);
    }
    return Py_BuildValue("(OO)", operations.get(), sessions.get());
  }
};

}
static PyModuleDef definition = {PyModuleDef_HEAD_INIT, "_pal_shell_host", "Native shell host owners", -1, nullptr};
PyMODINIT_FUNC PyInit__pal_shell_host() {
  auto* result = PyModule_Create(&definition);
  if(!result) return nullptr;
  if(shell_slot_transport::register_type(result)) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "REMOTE_GATE_VERSION", 1) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "ROUTE_REGISTRY_VERSION", 1) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "SLOT_REQUEST_VERSION", 1) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "OBSERVATION_LEDGER_VERSION", 5) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "HOST_RECOVERY_VERSION", 2) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "OUTPUT_CACHE_VERSION", 2) < 0) { Py_DECREF(result); return nullptr; }
  if(PyModule_AddIntConstant(result, "HOST_LIFECYCLE_VERSION", 1) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(portal::session_policy_py::register_fields(result)) {
    Py_DECREF(result);
    return nullptr;
  }
  try {
    // Portal generated types borrow this process-lifetime registration context.
    static auto* registration = new portal::py_backend::export_context_t;
    portal::py_backend::module_t module(result, portal::py_backend::ref_policy::borrowed);
    portal::exports::RemoteGate::register_all(*registration, module);
    portal::exports::RouteRegistry::register_all(*registration, module);
    portal::exports::SlotRequests::register_all(*registration, module);
    portal::exports::ObservationLedger::register_all(*registration, module);
    portal::exports::HostRecovery::register_all(*registration, module);
    portal::exports::OutputCache::register_all(*registration, module);
    portal::exports::LifecycleReply::register_all(*registration, module);
    return result;
  } catch(const std::exception& error) {
    Py_DECREF(result);
    PyErr_SetString(PyExc_RuntimeError, error.what());
    return nullptr;
  }
}
