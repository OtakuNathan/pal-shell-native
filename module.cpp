#include "runtime.h"
#include "native/service/output_reservations.hpp"
#include "native/service/operation_index.hpp"
#include "native/service/worker_events.hpp"
#include "native/service/worker_outputs.hpp"
#include "native/service/file_transfers.hpp"
#include "native/service/remote_gate.hpp"
#include "portal/extensions/flux_foundry/python_interpreter_executor.h"
#include <atomic>

namespace portal::pal_shell {
// Python ABI adapters over transport-independent native resource owners.
using GateOwner = ::pal::shell::service::RemoteGate;
struct GateRequest {
  GateOwner::Record record;
  GateOwner::Snapshot snapshot;
  GateOwner::Event event = GateOwner::Event::missing;
  bool has_snapshot = false, complete = false, control = false;
};
using GateStatus = GateOwner::Status;
struct GateReply { GateOwner::Error error; bool created; };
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
    else if(action == "result") error = owner_.result(r.operation, r.epoch, request.event, request.has_snapshot,
                                                     std::move(request.snapshot), request.complete);
    else if(action == "release") owner_.release(r.output, r.epoch);
    else throw std::invalid_argument("unknown remote gate action");
    return {error, false};
  }
  GateStatus status() const { return owner_.status(); }
  GateView view() const { return {owner_.operations(), owner_.retired(), owner_.epoch()}; }
  bool busy(std::string epoch, bool present, id_t session) const {
    return owner_.busy(present ? GateOwner::Epoch{std::move(epoch)} : std::nullopt, session);
  }
  std::string reduce(std::string kind, bool hold, std::string phase, std::string event) const {
    namespace domain = ::pal::shell::domain::remote;
    auto k = domain::parse_kind(kind); auto p = domain::parse_phase(phase); auto e = domain::parse_event(event);
    if(!k || !p || !e || !domain::valid(*k, *p)) throw std::invalid_argument("invalid remote reducer input");
    return std::string(domain::name(domain::advance(*k, hold, *p, *e)));
  }
};
struct TransferBytes { std::string value; };
using TransferRead = std::optional<std::string>;
class FileTransfers {
  ::pal::shell::service::FileTransfers owner_;
public:
  explicit FileTransfers(id_t limit) : owner_(limit) {}
  int status(std::string token) const { return owner_.status(token); }
  id_t size(std::string token) const { return owner_.size(token); }
  void set_limit(id_t limit) { owner_.set_limit(limit); }
  id_t reserved() const { return owner_.reserved(); }
  int begin(std::string token, id_t size, std::string digest) { return static_cast<int>(owner_.begin(std::move(token), size, std::move(digest))); }
  int store(std::string token, TransferBytes data) { return static_cast<int>(owner_.store(std::move(token), std::move(data.value))); }
  int replace(std::string old_token, std::string token, TransferBytes data) { return static_cast<int>(owner_.replace(old_token, std::move(token), std::move(data.value))); }
  int append(std::string token, id_t offset, TransferBytes data) { return static_cast<int>(owner_.append(token, offset, data.value)); }
  id_t received(std::string token) const { return owner_.received(token); }
  bool ready(std::string token) const { return owner_.ready(token); }
  int finish(std::string token, std::string digest) { return static_cast<int>(owner_.finish(token, digest)); }
  TransferRead read(std::string token, bool pending) const { return owner_.read(token, pending); }
  TransferRead chunk(std::string token, id_t offset) const { return owner_.chunk(token, offset); }
  void release(std::string token) { owner_.release(token); }
};
using OutputRecord = std::optional<::pal::shell::service::WorkerOutputs::Record>;
class WorkerOutputs {
  ::pal::shell::service::WorkerOutputs owner_;
public:
  // Portal's constructor declaration requires an explicit argument.
  explicit WorkerOutputs(bool) {}
  id_t count() const { return owner_.count(); }
  id_t active() const { return owner_.active(); }
  bool known(id_t id) const { return owner_.known(::pal::shell::contract::LocalOutputId{id}); }
  bool terminal(id_t id) const { return owner_.terminal(::pal::shell::contract::LocalOutputId{id}); }
  std::string execution(id_t id) const { return std::string(owner_.execution(::pal::shell::contract::LocalOutputId{id})); }
  void associate(id_t id, std::string operation) { owner_.associate(::pal::shell::contract::LocalOutputId{id}, std::move(operation)); }
  std::string observe(id_t id, std::string status, std::string payload, std::string token) {
    auto process = ::pal::shell::contract::parse_process_status(status);
    auto control = ::pal::shell::contract::parse_control_status(status);
    if(!process && !control) throw std::invalid_argument("invalid output receipt status");
    using Status = ::pal::shell::service::WorkerOutputs::Status;
    const Status receipt = process ? Status{*process} : Status{*control};
    const auto output = ::pal::shell::contract::LocalOutputId{id};
    using Result = ::pal::shell::service::WorkerOutputs::Observation;
    switch(owner_.observe(output, receipt, std::move(payload), std::move(token))) {
    case Result::updated:
    case Result::preserved_terminal: return std::string(owner_.token(output));
    case Result::invalid_output: throw std::invalid_argument("invalid output identity");
    case Result::invalid_token: throw std::invalid_argument("invalid output token");
    case Result::token_conflict: throw std::runtime_error("output token already bound to another output");
    }
    std::terminate();
  }
  OutputRecord get(std::string token) const { return owner_.get(token); }
  std::string retire(std::string token) { return owner_.retire(token); }
};
using EventPage = std::vector<::pal::shell::service::WorkerEvents::Record>;
class WorkerEvents {
  ::pal::shell::service::WorkerEvents owner_;
public:
  explicit WorkerEvents(id_t initial) : owner_(initial) {
    if(initial > ::pal::shell::service::WorkerEvents::maximum_cursor) throw std::invalid_argument("invalid initial event cursor");
  }
  id_t count() const { return owner_.count(); }
  id_t cursor() const { return owner_.cursor(); }
  void publish(id_t output, std::string status, bool watching, std::string payload, std::string execution) {
    auto process = ::pal::shell::contract::parse_process_status(status);
    if(!process) throw std::invalid_argument("invalid event process status");
    using Result = ::pal::shell::service::WorkerEvents::Publication;
    switch(owner_.publish(::pal::shell::contract::LocalOutputId{output}, *process, watching, std::move(payload), std::move(execution))) {
    case Result::retained:
    case Result::removed: return;
    case Result::invalid_output: throw std::invalid_argument("invalid event output identity");
    case Result::exhausted: throw std::runtime_error("worker event cursor exhausted");
    }
    std::terminate();
  }
  bool associate(id_t output, std::string execution) { return owner_.associate(::pal::shell::contract::LocalOutputId{output}, std::move(execution)); }
  void discard(id_t output) { (void)owner_.discard(::pal::shell::contract::LocalOutputId{output}); }
  bool after(id_t cursor) const { return owner_.after(::pal::shell::contract::WorkerEventCursor{cursor}); }
  EventPage page(id_t cursor, id_t limit) const { return owner_.page(::pal::shell::contract::WorkerEventCursor{cursor}, limit); }
};
class OperationIndex {
  ::pal::shell::service::OperationIndex owner_;
public:
  explicit OperationIndex(id_t limit) : owner_(limit) {
    if(!owner_.valid()) throw std::invalid_argument("invalid operation journal capacity");
  }
  bool set_limit(id_t limit) { return owner_.set_limit(limit); }
  id_t count() const { return owner_.count(); }
  int admit(std::string operation, std::string fingerprint) {
    return static_cast<int>(owner_.admit(std::move(operation), std::move(fingerprint)));
  }
  id_t generation(std::string operation) const { return owner_.generation(operation); }
  std::string fingerprint(std::string operation, id_t generation) const {
    auto value = owner_.fingerprint(operation, generation);
    if(!value) throw std::invalid_argument("operation identity is not recorded");
    return std::string(*value);
  }
  std::string state(std::string operation, id_t generation) const {
    auto value = owner_.state(operation, generation);
    if(!value) throw std::invalid_argument("stale operation identity");
    return std::string(*value);
  }
  std::string payload(std::string operation, id_t generation, bool error) const {
    auto value = owner_.payload(operation, generation, error);
    if(!value) throw std::invalid_argument("stale operation identity");
    return std::string(*value);
  }
  bool prepare(std::string operation, id_t generation) { return owner_.prepare(operation, generation); }
  bool commit(std::string operation, id_t generation) { return owner_.commit(operation, generation); }
  bool settle(std::string operation, id_t generation, std::string result, std::string error, bool failed) {
    return owner_.settle(operation, generation, std::move(result), std::move(error), failed);
  }
  bool replace_result(std::string operation, id_t generation, std::string result) {
    return owner_.replace_result(operation, generation, std::move(result));
  }
  bool forget_unsubmitted(std::string operation, id_t generation) { return owner_.forget_unsubmitted(operation, generation); }
};
class OutputReservations {
  ::pal::shell::service::OutputReservations owner_;
public:
  OutputReservations(id_t output, id_t retained) : owner_(output, retained) {
    if(!owner_.valid()) throw std::invalid_argument("invalid output reservation budget");
  }
  id_t count() const { return owner_.count(); }
  id_t reserved_bytes() const { return owner_.reserved_bytes(); }
  bool available() const { return owner_.available(); }
  bool add(std::string operation) {
    using Admission = ::pal::shell::service::OutputReservations::Admission;
    switch(owner_.reserve(std::move(operation))) {
    case Admission::reserved:
    case Admission::existing: return true;
    case Admission::capacity: return false;
    case Admission::invalid_identity: throw std::invalid_argument("invalid reservation operation identity");
    }
    std::terminate();
  }
  void discard(std::string operation) { (void)owner_.release(operation); }
};
class Runtime : public Engine {
public:
  explicit Runtime(unsigned capacity) : Engine(capacity) {}
  ~Runtime() { close(); }

  void bind(std::function<void(const Event&)> callback) {
    Engine::bind([this](const Event& event) {
      auto snapshot = std::make_shared<Event>(event);
      gil_.dispatch(flux_foundry::task_wrapper_sbo([this, snapshot]() noexcept {
        delivering_ = this;
        try {
          callback_(*snapshot);
        } catch(...) {
          ++errors_;
          PyErr_Clear();
        }
        delivering_ = nullptr;
      }));
    });
    callback_ = std::move(callback);
  }

  void close() {
    if(delivering_ == this) throw std::runtime_error("close must be called on the host thread, outside the native callback");
    if(closing_.exchange(true)) return;
    // As in the legacy binding, process reaping must allow other Python threads to run.
    PyThreadState* released = PyGILState_Check() ? PyEval_SaveThread() : nullptr;
    try {
      Engine::close();
    } catch(...) {
      if(released) PyEval_RestoreThread(released);
      throw;
    }
    if(released) PyEval_RestoreThread(released);
    gil_.shutdown();
    callback_ = {};
  }

  int callback_errors() const { return errors_.load() + Engine::callback_errors(); }

private:
  inline static thread_local Runtime* delivering_ = nullptr;
  std::atomic<int> errors_{0};
  std::atomic<bool> closing_{false};
  std::function<void(const Event&)> callback_;
  flux_foundry_extensions::python_interpreter_executor gil_;
};
}
#define PORTAL_IMPORT_DEF "import.def"
#define PORTAL_EXPORT_DEF "export.def"
#include "portal/portal.h"
#include "portal/backends/python.h"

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
  else if(process && ::pal::shell::contract::terminal(*process))
    result.event = result.output.empty() ? Owner::Event::terminal_empty : Owner::Event::terminal;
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
template <> struct py_backend::converter<pal_shell::TransferBytes> {
  static optional<pal_shell::TransferBytes> from(context_t&, PyObject* value) {
    if(!PyBytes_Check(value)) return {};
    return optional<pal_shell::TransferBytes>(pal_shell::TransferBytes{
      std::string(PyBytes_AS_STRING(value), static_cast<std::size_t>(PyBytes_GET_SIZE(value)))});
  }
};
template <> struct py_backend::converter<pal_shell::TransferRead> {
  static PyObject* to(context_t&, const pal_shell::TransferRead& value) {
    return value ? PyBytes_FromStringAndSize(value->data(), value->size()) : Py_NewRef(Py_None);
  }
};
template <> struct py_backend::converter<pal_shell::OutputRecord> {
  static PyObject* to(context_t&, const pal_shell::OutputRecord& record) {
    if(!record) return Py_NewRef(Py_None);
    py_backend::object_ref result(PyDict_New(), py_backend::ref_policy::owned);
    if(!result) throw std::runtime_error("output record allocation failed");
    py_backend::object_ref id(PyLong_FromUnsignedLongLong(record->native_id.value()), py_backend::ref_policy::owned);
    py_backend::object_ref payload(PyUnicode_DecodeUTF8(record->payload.data(), record->payload.size(), "strict"), py_backend::ref_policy::owned);
    if(!id || !payload || PyDict_SetItemString(result.get(), "native_id", id.get()) || PyDict_SetItemString(result.get(), "payload", payload.get()))
      throw std::runtime_error("output record conversion failed");
    return result.release();
  }
};
template <> struct py_backend::converter<pal_shell::EventPage> {
  static PyObject* to(context_t&, const pal_shell::EventPage& page) {
    py_backend::object_ref result(PyList_New(page.size()), py_backend::ref_policy::owned);
    if(!result) throw std::runtime_error("event page allocation failed");
    Py_ssize_t index = 0;
    for(const auto& record : page) {
      py_backend::object_ref item(PyDict_New(), py_backend::ref_policy::owned);
      if(!item) throw std::runtime_error("event record allocation failed");
      auto put = [&](const char* key, PyObject* raw) {
        py_backend::object_ref value(raw, py_backend::ref_policy::owned);
        if(!value || PyDict_SetItemString(item.get(), key, value.get())) throw std::runtime_error("event page conversion failed");
      };
      put("cursor", PyLong_FromUnsignedLongLong(record.cursor.value()));
      put("payload", PyUnicode_DecodeUTF8(record.payload.data(), record.payload.size(), "strict"));
      put("execution_id", PyUnicode_DecodeUTF8(record.execution.data(), record.execution.size(), "strict"));
      PyList_SET_ITEM(result.get(), index++, item.release());
    }
    return result.release();
  }
};
template <> struct py_backend::converter<pal_shell::Event> {
  static PyObject* to(context_t&, const pal_shell::Event& event) {
    py_backend::object_ref result(PyDict_New(), py_backend::ref_policy::owned);
    if(!result) throw std::runtime_error("event allocation failed");
    auto put = [&result](const char* key, PyObject* raw) {
      py_backend::object_ref value(raw, py_backend::ref_policy::owned);
      if(!value || PyDict_SetItemString(result.get(), key, value.get())) throw std::runtime_error("event conversion failed");
    };
    put("request_id", PyLong_FromUnsignedLongLong(event.request));
    put("session_id", PyLong_FromUnsignedLongLong(event.session));
    put("output_id", PyLong_FromUnsignedLongLong(event.output));
    put("event_kind", PyUnicode_FromString(event.event_kind.c_str()));
    put("event_sequence", PyLong_FromUnsignedLongLong(event.event_sequence));
    put("watch_generation", PyLong_FromUnsignedLongLong(event.watch_generation));
    put("watching", PyBool_FromLong(event.watching));
    put("elapsed_ms", PyLong_FromUnsignedLongLong(event.elapsed_ms));
    put("remaining_ms", event.has_deadline ? PyLong_FromUnsignedLongLong(event.remaining_ms) : Py_NewRef(Py_None));
    put("wake_remaining_ms", event.has_wake ? PyLong_FromUnsignedLongLong(event.wake_remaining_ms) : Py_NewRef(Py_None));
    put("status", PyUnicode_FromString(event.status.c_str()));
    put("error", PyUnicode_DecodeUTF8(event.error.data(), event.error.size(), "replace"));
    if(!event.observation_error.empty())
      put("observation_error", PyUnicode_DecodeUTF8(event.observation_error.data(), event.observation_error.size(), "replace"));
    put("stdout_path", PyUnicode_DecodeFSDefault(event.stdout_path.c_str()));
    put("stderr_path", PyUnicode_DecodeFSDefault(event.stderr_path.c_str()));
    if(event.inline_output) {
      put("stdout_bytes", PyBytes_FromStringAndSize(event.stdout_bytes.data(), event.stdout_bytes.size()));
      put("stderr_bytes", PyBytes_FromStringAndSize(event.stderr_bytes.data(), event.stderr_bytes.size()));
    }
    put("stdout_total", event.stdout_total ? PyLong_FromUnsignedLongLong(*event.stdout_total) : Py_NewRef(Py_None));
    put("stderr_total", event.stderr_total ? PyLong_FromUnsignedLongLong(*event.stderr_total) : Py_NewRef(Py_None));
    put("truncated", PyBool_FromLong(event.truncated));
    put("tty", PyBool_FromLong(event.tty));
    put("returncode", event.has_returncode ? PyLong_FromLong(event.returncode) : Py_NewRef(Py_None));
    put("signal", PyLong_FromLong(event.signal));
    return result.release();
  }
};
}

static PyModuleDef module_definition = {
    PyModuleDef_HEAD_INIT, "_pal_shell_runtime", "Pal native shell execution backend.", -1, nullptr, nullptr, nullptr, nullptr, nullptr};

PyMODINIT_FUNC PyInit__pal_shell_runtime() {
  PyObject* result = PyModule_Create(&module_definition);
  if(!result) return nullptr;
  if(PyModule_AddIntConstant(result, "API_VERSION", 2) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "REMOTE_GATE_VERSION", 1) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "WORKER_JOURNAL_VERSION", 4) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "PRIVILEGE_GATE_VERSION", 1) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "STDIN_VERSION", 1) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  try {
    // Generated callables borrow their export context. Keep registration
    // metadata for the process lifetime, like a static extension type; do
    // not DECREF its types from a C++ destructor after Py_Finalize.
    // Runtime instances and their worker resources remain explicitly owned.
    static auto* registration = new portal::py_backend::export_context_t;
    auto& ctx = *registration;
    portal::py_backend::module_t module(result, portal::py_backend::ref_policy::borrowed);
    portal::exports::Runtime::register_all(ctx, module);
    portal::exports::OutputReservations::register_all(ctx, module);
    portal::exports::OperationIndex::register_all(ctx, module);
    portal::exports::WorkerEvents::register_all(ctx, module);
    portal::exports::WorkerOutputs::register_all(ctx, module);
    portal::exports::FileTransfers::register_all(ctx, module);
    portal::exports::RemoteGate::register_all(ctx, module);
    using Signature =
        void(portal::object_param<portal::export_classes::Runtime, portal::export_t>, portal::callable_param<portal::import_symbols::notify, portal::import_t>);
    portal::export_connect<Signature>(ctx, module, [](portal::pal_shell::Runtime& runtime, auto& callback) {
      using Context = std::decay_t<decltype(callback)>;
      auto context = std::make_shared<Context>(std::move(callback));
      runtime.bind([context](const portal::pal_shell::Event& event) { portal::call_notify(*context, event); });
    });
    return result;
  } catch(const std::exception& error) {
    Py_DECREF(result);
    PyErr_SetString(PyExc_RuntimeError, error.what());
    return nullptr;
  }
}
