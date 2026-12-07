#include "native/bindings/observation_ledger_reply.hpp"
#include "native/bindings/host_recovery.hpp"
#include "native/bindings/lifecycle_reply.hpp"
#include "native/bindings/output_cache.hpp"
#include "native/bindings/route_policy.hpp"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
static bool fail_reply = false;
extern "C" PyObject* __wrap_Py_BuildValue(char const* format, ...) {
  if(std::exchange(fail_reply, false)) {
    PyErr_NoMemory();
    return nullptr;
  }
  va_list args;
  va_start(args, format);
  auto* result = Py_VaBuildValue(format, args);
  va_end(args);
  return result;
}
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "observation publication line %d: %s\n", __LINE__, #x);                                                                             \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
int main() {
  Py_Initialize();
  {
    portal::pal_shell::RouteRegistry routes(true);
    portal::py_backend::export_context_t context;
    auto id = routes.create(1, "epoch", "operation", "turn", "execution");
    routes.bind(false, 0, "operation", id);
    auto* raw =
        Py_BuildValue("{s:s,s:s,s:K,s:s,s:K}", "runtime_epoch", "epoch", "status", "running", "session_id", 7ULL, "output_id", "output", "stdout_total", 2ULL);
    CHECK(raw);
    auto input = portal::py_backend::converter<portal::pal_shell::RouteObservation>::from(context, raw);
    Py_DECREF(raw);
    CHECK(input);
    auto accepted = routes.adopt(id, std::move(*input), "owning raw receipt");
    CHECK(!accepted.code && accepted.session == (1ULL << 48));
    fail_reply = true;
    CHECK(portal::py_backend::converter<portal::pal_shell::RouteAdoption>::to(context, accepted) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(routes.lookup(false, 0, "operation") == id && routes.lookup(true, accepted.session, "") == id);
    CHECK(routes.read_text(id, "latest_result") == "owning raw receipt");
    CHECK(routes.context_values(id).policy.flags & ::pal::shell::domain::route_bit(::pal::shell::domain::RouteFlag::resolved));
    routes.retire_output(id);
    routes.release(id);
    CHECK(routes.count() == 0);
  }
  {
    auto directory = std::filesystem::temp_directory_path() / ("shell-cache-publication-" + std::to_string(uv_hrtime()));
    CHECK(std::filesystem::create_directory(directory));
    auto owner = std::make_unique<portal::pal_shell::OutputCache>(directory.string());
    portal::py_backend::export_context_t context;
    auto reply = owner->cache_begin(1, "epoch", "output", 0, 0, false);
    CHECK(reply.code == 0);
    fail_reply = true;
    CHECK(portal::py_backend::converter<portal::pal_shell::CacheStatus>::to(context, reply) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    auto deadline = uv_hrtime() + 5000000000ULL;
    while(owner->io_pending() && uv_hrtime() < deadline) {
      CHECK(owner->drive() == 0);
      uv_sleep(1);
    }
    CHECK(owner->io_pending() == 0 && owner->cache_inspect(reply.ticket).code == 2);
    auto replacement = owner->cache_begin(1, "epoch", "output", 0, 0, false);
    CHECK(replacement.code == 0 && replacement.ticket != reply.ticket);
    while(owner->cache_inspect(replacement.ticket).stage != 3 && uv_hrtime() < deadline) {
      CHECK(owner->drive() == 0);
      uv_sleep(1);
    }
    CHECK(owner->cache_inspect(replacement.ticket).stage == 3);
    auto owned = owner->cache_result(replacement.ticket);
    auto* value = portal::py_backend::converter<portal::pal_shell::CacheValue>::to(context, owned);
    CHECK(value && PyTuple_CheckExact(value) && PyTuple_GET_SIZE(value) == 6);
    Py_DECREF(value);
    CHECK(owner->cache_retire(replacement.ticket) == 0);
    auto* local_dict = Py_BuildValue("{s:y#,s:i,s:i}", "stdout_bytes", "owned", static_cast<Py_ssize_t>(5), "stdout_total", 3, "stdout_offset", 1);
    CHECK(local_dict);
    auto local = portal::py_backend::converter<portal::pal_shell::LocalOutput>::from(context, local_dict);
    Py_DECREF(local_dict);
    CHECK(local && local->inlined[0] && local->bytes[0].size == 3 && local->bytes[0].bytes[0] == 'w');
    auto local_reply = owner->cache_local_begin("epoch", "inline", std::move(*local), true);
    CHECK(local_reply.code == 0 && owner->cache_inspect(local_reply.ticket).stage == 3);
    fail_reply = true;
    CHECK(portal::py_backend::converter<portal::pal_shell::CacheStatus>::to(context, local_reply) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(owner->cache_inspect(local_reply.ticket).code == 2 && owner->cache_count() == 1);
    owner.reset(); // Cold destruction joins native file cleanup before releasing the ABI route.
    CHECK(std::filesystem::is_empty(directory) && std::filesystem::remove(directory));
  }
  {
    portal::pal_shell::LifecycleReply reply(true);
    auto* value = PyLong_FromLong(1000);
    CHECK(value && reply.ready());
    CHECK(reply.complete(false, {portal::py_backend::object_ref(value, portal::py_backend::ref_policy::owned)}) == 0);
    CHECK(reply.complete(false, {portal::py_backend::object_ref(Py_None)}) == 7);
    auto result = reply.take();
    portal::py_backend::export_context_t context;
    auto* owning = portal::py_backend::converter<portal::pal_shell::LifecycleResult>::to(context, std::move(result));
    CHECK(owning == value && PyLong_AsLong(owning) == 1000);
    Py_DECREF(owning);
    portal::pal_shell::LifecycleReply failed(true);
    CHECK(failed.complete(true, {portal::py_backend::object_ref(Py_None)}) == 1);
    auto* error = PyObject_CallFunction(PyExc_ValueError, "s", "lifecycle fixture");
    CHECK(error && failed.complete(true, {portal::py_backend::object_ref(error, portal::py_backend::ref_policy::owned)}) == 0);
    auto failure = failed.take();
    CHECK(portal::py_backend::converter<portal::pal_shell::LifecycleResult>::to(context, std::move(failure)) == nullptr);
    CHECK(PyErr_ExceptionMatches(PyExc_ValueError));
    PyErr_Clear();
  }
  {
    portal::pal_shell::HostRecovery owner(1);
    portal::py_backend::export_context_t context;
    using Converter = portal::py_backend::converter<portal::pal_shell::RecoveryReply>;
    auto reply = owner.start("output:one", "event:1", true);
    fail_reply = true;
    CHECK(Converter::to(context, reply) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(owner.pending() == 0 && owner.inspect(reply.ticket).code == 2);
    auto next = owner.start("output:one", "event:2", true);
    auto duplicate = owner.start("output:one", "event:3", true);
    CHECK(next.ticket != reply.ticket && duplicate.ticket == next.ticket);
    fail_reply = true;
    CHECK(Converter::to(context, duplicate) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(owner.pending() == 1 && owner.inspect(next.ticket).code == 0);
    CHECK(owner.abandon(next.ticket) == 0 && owner.pending() == 0);
    auto waiter = owner.park(false);
    fail_reply = true;
    CHECK(Converter::to(context, waiter) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(owner.pending() == 0 && owner.inspect(waiter.ticket).code == 2);
    auto periodic = owner.start_poll("[1,epoch]");
    CHECK(periodic.code == 0);
    fail_reply = true;
    CHECK(Converter::to(context, periodic) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(owner.pending() == 0 && owner.inspect(periodic.ticket).code == 2);
  }
  {
    auto owner = std::make_unique<portal::pal_shell::ObservationLedger>(true);
    portal::py_backend::export_context_t context;
    using Converter = portal::py_backend::converter<portal::pal_shell::ObservationReply>;
    pal::shell::service::SessionPatch policy;
    policy.present[static_cast<std::size_t>(pal::shell::service::SessionField::committed)] = true;
    policy.values[static_cast<std::size_t>(pal::shell::service::SessionField::committed)] = pal::shell::service::SessionValue::flag(true);
    auto session = owner->session_prepare("7", policy);
    CHECK(owner->session_publish(session.value) == 0);
    auto work = owner->work_begin("7", false, 0);
    fail_reply = true;
    CHECK(Converter::to(context, work) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(owner->work_start(work.value) == 2);
    auto fresh_work = owner->work_begin("7", false, 0);
    CHECK(fresh_work.value != work.value && owner->work_start(fresh_work.value) == 0);
    CHECK(owner->work_abort(fresh_work.value) == 7 && owner->work_finish(fresh_work.value) == 0);
    auto failed_session = owner->session_prepare("7", policy);
    fail_reply = true;
    CHECK(Converter::to(context, failed_session) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(owner->session_publish(failed_session.value) == 2);
    CHECK(owner->session_get(session.value, "committed").receipt.code == pal::shell::service::ObservationLedger::Code::ok);
    portal::pal_shell::PendingInput pending_raw;
    auto pending = owner->pending_prepare("call", "turn", "", pending_raw, 8);
    CHECK(owner->pending_publish(pending.value) == 0);
    auto pending_replacement = owner->pending_prepare("call", "turn", "", pending_raw, 9);
    fail_reply = true;
    CHECK(Converter::to(context, pending_replacement) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(owner->pending_publish(pending_replacement.value) == 2);
    CHECK(owner->pending_flags(pending.value).code == pal::shell::service::ObservationLedger::Code::ok);
    CHECK(owner->pending_mark(pending.value, 1) == 0 && owner->pending_commit(pending.value) == 4);
    CHECK(owner->pending_flags(pending.value).code == pal::shell::service::ObservationLedger::Code::missing);
    portal::pal_shell::ObservationInput raw;
    raw.fields[static_cast<std::size_t>(pal::shell::domain::ObservationField::status)].value = std::string("running");
    auto captured = owner->capture("7", raw);
    fail_reply = true;
    CHECK(Converter::to(context, captured) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(owner->publish_capture(captured.value) == 2);
    auto replacement = owner->capture("7", raw);
    CHECK(replacement.generation == 1 && replacement.value != captured.value);
    auto* dto = Converter::to(context, replacement);
    CHECK(dto != nullptr);
    Py_DECREF(dto);
    CHECK(owner->publish_capture(replacement.value) == 0);
    auto changed = raw;
    changed.fields[static_cast<std::size_t>(pal::shell::domain::ObservationField::status)].value = std::string("exited");
    auto failed_update = owner->capture("7", changed);
    CHECK(failed_update.generation == 2);
    fail_reply = true;
    CHECK(Converter::to(context, failed_update) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(owner->matches_snapshot("7", raw) == 0);
    CHECK(owner->matches_snapshot("7", changed) == 7);
    auto retry_update = owner->capture("7", changed);
    CHECK(retry_update.generation == 2);
    CHECK(owner->discard_capture(retry_update.value) == 0);
    raw.order.sequence = pal::shell::contract::EventSequence{1};
    raw.order.bytes.stdout_bytes = pal::shell::contract::ByteCursor{4};
    auto offered = owner->offer("7", "epoch:7", "one", 1, raw);
    CHECK(offered.code == pal::shell::service::ObservationLedger::Code::ok);
    fail_reply = true;
    CHECK(Converter::to(context, offered) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(owner->prepared(offered.value) == 2);
    auto fresh = owner->offer("7", "epoch:7", "one", 1, raw);
    CHECK(fresh.value != offered.value);
    auto* value = Converter::to(context, fresh);
    CHECK(value != nullptr);
    Py_DECREF(value);
    CHECK(owner->prepared(fresh.value) == 0);
    auto claim = owner->claim(fresh.value);
    fail_reply = true;
    CHECK(Converter::to(context, claim) == nullptr && PyErr_ExceptionMatches(PyExc_MemoryError));
    PyErr_Clear();
    CHECK(owner->eligible(fresh.value, true, false) == 0);
    auto next = owner->claim(fresh.value);
    CHECK(next.generation > claim.generation);
    CHECK(owner->finish(fresh.value, claim.generation, true) == 8);
    CHECK(owner->finish(fresh.value, next.generation, true) == 0);
    CHECK(owner->acknowledge(fresh.value, next.generation) == 0);
    CHECK(owner->retire(fresh.value) == 0);
    CHECK(owner->close() == 0);
  }
  CHECK(Py_FinalizeEx() == 0);
  std::puts("Portal observation: failed offer/claim publication compensates original native authority");
}
