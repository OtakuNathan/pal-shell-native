#include "runtime.h"
#ifdef PAL_SHELL_FILE_LOGICAL
#include "native/bindings/file_authority.hpp"
#endif
#include "native/service/output_reservations.hpp"
#include "native/service/operation_index.hpp"
#include "native/service/worker_events.hpp"
#include "native/service/worker_outputs.hpp"
#include "native/service/file_transfers.hpp"
#include "native/bindings/common_worker.hpp"
#include "portal/extensions/flux_foundry/python_interpreter_executor.h"
#include <atomic>

namespace portal::pal_shell {
// Python ABI adapters over transport-independent native resource owners.
struct TransferBytes {
  std::string value;
};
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
  int replace(std::string old_token, std::string token, TransferBytes data) {
    return static_cast<int>(owner_.replace(old_token, std::move(token), std::move(data.value)));
  }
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
    case Result::preserved_terminal:
      return std::string(owner_.token(output));
    case Result::invalid_output:
      throw std::invalid_argument("invalid output identity");
    case Result::invalid_token:
      throw std::invalid_argument("invalid output token");
    case Result::token_conflict:
      throw std::runtime_error("output token already bound to another output");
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
    case Result::removed:
      return;
    case Result::invalid_output:
      throw std::invalid_argument("invalid event output identity");
    case Result::exhausted:
      throw std::runtime_error("worker event cursor exhausted");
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
  int admit(std::string operation, std::string fingerprint) { return static_cast<int>(owner_.admit(std::move(operation), std::move(fingerprint))); }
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
  bool replace_result(std::string operation, id_t generation, std::string result) { return owner_.replace_result(operation, generation, std::move(result)); }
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
    case Admission::existing:
      return true;
    case Admission::capacity:
      return false;
    case Admission::invalid_identity:
      throw std::invalid_argument("invalid reservation operation identity");
    }
    std::terminate();
  }
  void discard(std::string operation) { (void)owner_.release(operation); }
};
class Runtime : public Engine {
public:
  struct Callback {
    virtual ~Callback() = default;
    virtual void invoke(const Event&) = 0;
  };
  explicit Runtime(unsigned capacity) : Engine(capacity) {}
  ~Runtime() { close(); }

  void bind_owned(std::unique_ptr<Callback> callback) {
    callback_ = std::move(callback);
    Engine::bind([this](const Event& event) {
      auto snapshot = std::make_unique<Event>(event);
      gil_.dispatch(flux_foundry::task_wrapper_sbo([this, snapshot = std::move(snapshot)]() noexcept {
        delivering_ = this;
        try {
          if(callback_) callback_->invoke(*snapshot);
        } catch(...) {
          ++errors_;
          PyErr_Clear();
        }
        delivering_ = nullptr;
      }));
    });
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
    callback_.reset();
  }

  int callback_errors() const { return errors_.load() + Engine::callback_errors(); }

private:
  inline static thread_local Runtime* delivering_ = nullptr;
  std::atomic<int> errors_{0};
  std::atomic<bool> closing_{false};
  std::unique_ptr<Callback> callback_;
  flux_foundry_extensions::python_interpreter_executor gil_;
};
}
#define PORTAL_IMPORT_DEF "import.def"
#define PORTAL_EXPORT_DEF "export.def"
#include "portal/portal.h"
#include "portal/backends/python.h"
#ifdef PAL_SHELL_FILE_LOGICAL
#include "live/execution_logical_converters.hpp"
#include "live/execution_file_registry_converters.hpp"
#include "live/execution_file_commit_converters.hpp"
#include "live/execution_file_io_converters.hpp"
#include "live/execution_file_read_converters.hpp"
#include "live/execution_file_text_converters.hpp"
#ifndef _WIN32
#include "live/execution_file_async_converters.hpp"
#endif
namespace portal::pal_shell {
#define PAL_FILE_SCOPE_CLASS FileAuthority
#include "live/execution_file_scope_binding.inc"
#undef PAL_FILE_SCOPE_CLASS
}
#endif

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
template <> struct py_backend::converter<pal_shell::TransferBytes> {
  static optional<pal_shell::TransferBytes> from(context_t&, PyObject* value) {
    if(!PyBytes_Check(value)) return {};
    return optional<pal_shell::TransferBytes>(
        pal_shell::TransferBytes{std::string(PyBytes_AS_STRING(value), static_cast<std::size_t>(PyBytes_GET_SIZE(value)))});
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
  if(PyModule_AddIntConstant(result, "OUTPUT_CHUNK_VERSION", 1) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
#ifdef PAL_SHELL_FILE_LOGICAL
  constexpr int file_logical_version = 1;
#else
  constexpr int file_logical_version = 0; // Explicit legacy oracle has no Lease domain.
#endif
  if(PyModule_AddIntConstant(result, "FILE_LOGICAL_VERSION", file_logical_version) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "FILE_REGISTRY_VERSION", file_logical_version * 2) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "FILE_COMMIT_VERSION", file_logical_version) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "FILE_IO_VERSION", file_logical_version) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "FILE_CANCEL_VERSION", file_logical_version) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
#if defined(PAL_SHELL_FILE_LOGICAL) && !defined(_WIN32)
  constexpr int file_async_version = 2;
#else
  constexpr int file_async_version = 0;
#endif
  if(PyModule_AddIntConstant(result, "FILE_ASYNC_VERSION", file_async_version) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "FILE_TEXT_VERSION", file_logical_version) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "FILE_READ_VERSION", file_logical_version) < 0) {
    Py_DECREF(result);
    return nullptr;
  }
  if(PyModule_AddIntConstant(result, "COMMON_WORKER_VERSION", 1) < 0) {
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
#ifdef PAL_SHELL_FILE_LOGICAL
    portal::exports::FileAuthority::register_all(ctx, module);
#endif
    portal::exports::OutputReservations::register_all(ctx, module);
    portal::exports::OperationIndex::register_all(ctx, module);
    portal::exports::WorkerEvents::register_all(ctx, module);
    portal::exports::WorkerOutputs::register_all(ctx, module);
    portal::exports::FileTransfers::register_all(ctx, module);
    portal::exports::CommonWorker::register_all(ctx, module);
    using Signature =
        void(portal::object_param<portal::export_classes::Runtime, portal::export_t>, portal::callable_param<portal::import_symbols::notify, portal::import_t>);
    portal::export_connect<Signature>(ctx, module, [](portal::pal_shell::Runtime& runtime, auto& callback) {
      using Context = std::decay_t<decltype(callback)>;
      struct OwnedCallback final : portal::pal_shell::Runtime::Callback {
        Context ctx;
        explicit OwnedCallback(Context c) : ctx(std::move(c)) {}
        void invoke(const portal::pal_shell::Event& event) override { portal::call_notify(ctx, event); }
      };
      runtime.bind_owned(std::make_unique<OwnedCallback>(std::move(callback)));
    });
    return result;
  } catch(const std::exception& error) {
    Py_DECREF(result);
    PyErr_SetString(PyExc_RuntimeError, error.what());
    return nullptr;
  }
}
