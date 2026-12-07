// Shell wire projection. Python payloads remain opaque bytes; framing, typed
// dispatch and codec errors belong to Portal, I/O completion to FF/libuv.
#define PORTAL_IMPORT_DEF "rpc.def"
#define PORTAL_EXPORT_DEF "rpc.def"
#include "portal/portal.h"
#include "portal/backends/rpc.h"
#include "portal/backends/python_api.h"
#include <flow/flow.h>
#include <extension/external_async_awaitable.h>
#include <uv.h>
#ifndef _WIN32
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>
#endif
#include <cerrno>
#include <algorithm>
#include <utility>
#include <memory>
#include <stdexcept>

#include "rpc_transport.h"
#include "native/bindings/client_requests.hpp"
#include "native/bindings/retained_reply.hpp"
#include "native/domain/flow_failure.hpp"

namespace {
namespace ff = flux_foundry;
using Bytes = portal::rpc::bytes;
constexpr std::size_t max_frame = 1024 * 1024;
constexpr auto symbol = "shell_request";
#ifndef _WIN32
struct Input { int fd; Bytes request; int timeout; uv_loop_t* loop; };
struct Io {
    uv_poll_t poll{};
    uv_timer_t timer{};
    int fd = -1;
    pal::shell::domain::RpcExchangeLifecycle lifecycle{};
    Bytes write, read;
    std::size_t sent = 0, expected = 4;
    std::string error;
    ff::extension::external_async_callback_fp_t callback = nullptr;
    void* user = nullptr;
    ~Io() { if (fd >= 0) ::close(fd); }
    static void closed(uv_handle_t* h) noexcept {
        auto* s = static_cast<Io*>(h->data);
        (void)s->lifecycle.handle_closed();
        if (s->lifecycle.closed()) s->callback(s->user);
    }
    void finish(const char* message = nullptr) noexcept {
        if (lifecycle.closing_or_closed()) return;
        const auto handles = lifecycle.open_handles();
        if (message && error.empty()) {
            try { error.assign(message); } catch (...) {}
        }
        (void)lifecycle.begin_close();
        if (handles >= 1) { uv_poll_stop(&poll); uv_close(reinterpret_cast<uv_handle_t*>(&poll), closed); }
        if (handles >= 2) { uv_timer_stop(&timer); uv_close(reinterpret_cast<uv_handle_t*>(&timer), closed); }
        if (lifecycle.closed()) callback(user);
    }
    void progress(int status, int events) noexcept {
        if (lifecycle.closing_or_closed()) return;
        if (status < 0) { finish(uv_strerror(status)); return; }
        if ((events & UV_WRITABLE) && sent < write.size()) {
#ifdef MSG_NOSIGNAL
            const auto n = ::send(fd, write.data() + sent, write.size() - sent, MSG_NOSIGNAL);
#else
            const auto n = ::send(fd, write.data() + sent, write.size() - sent, 0);
#endif
            if (n > 0) sent += n;
            else if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) { finish("RPC send failed"); return; }
        }
        if (events & UV_READABLE) {
            unsigned char buffer[65536];
            const auto n = ::recv(fd, buffer, std::min(sizeof(buffer), expected - read.size()), 0);
            if (n == 0) { finish("RPC connection closed"); return; }
            if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) { finish("RPC receive failed"); return; }
            if (n > 0) {
                try { read.insert(read.end(), buffer, buffer + n); }
                catch (...) { finish("RPC allocation failed"); return; }
                if (expected == 4 && read.size() == 4) {
                    const std::size_t size = (std::size_t(read[0]) << 24) | (std::size_t(read[1]) << 16)
                        | (std::size_t(read[2]) << 8) | read[3];
                    if (!size || size > max_frame) { finish("RPC frame limit exceeded"); return; }
                    expected += size;
                }
                if (read.size() == expected) { finish(); return; }
            }
        }
        const int flags = UV_READABLE | (sent < write.size() ? UV_WRITABLE : 0);
        const int code = uv_poll_start(&poll, flags, [](uv_poll_t* p, int status, int events) {
            static_cast<Io*>(p->data)->progress(status, events);
        });
        if (code) finish(uv_strerror(code));
    }
};
struct SocketExchange {
    struct context_t { Io* state = nullptr; uv_loop_t* loop; int timeout; };
    using result_t = Io*;
    static int init_ctx(context_t* c, Input* in) noexcept {
        c->loop = in->loop; c->timeout = in->timeout;
        try {
            auto owned = std::unique_ptr<Io>(new(std::nothrow) Io());
            if (!owned) return -1;
            auto* s = owned.get();
            s->fd = dup(in->fd);
            if (s->fd < 0 || fcntl(s->fd, F_SETFL, fcntl(s->fd, F_GETFL) | O_NONBLOCK) < 0) return -1;
#ifdef SO_NOSIGPIPE
            int yes = 1; setsockopt(s->fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
            auto size = in->request.size();
            if (!size || size > max_frame) return -1;
            s->write = {static_cast<unsigned char>(size >> 24), static_cast<unsigned char>(size >> 16),
                       static_cast<unsigned char>(size >> 8), static_cast<unsigned char>(size)};
            s->write.insert(s->write.end(), in->request.begin(), in->request.end());
            c->state = owned.release();
            return 0;
        } catch (...) { return -1; }
    }
    static void destroy_ctx(context_t* c) noexcept { delete c->state; }
    static void free_result(result_t s) noexcept { delete s; }
    static result_t collect(context_t* c) noexcept { return std::exchange(c->state, nullptr); }
    static int submit(context_t* c, ff::extension::external_async_callback_fp_t callback, void* user) noexcept {
        auto* s = c->state; s->callback = callback; s->user = user;
        int code = uv_poll_init(c->loop, &s->poll, s->fd);
        if (code) { s->finish(uv_strerror(code)); return 0; }
        (void)s->lifecycle.handle_init(); s->poll.data = s;
        code = uv_timer_init(c->loop, &s->timer);
        if (code) { s->finish(uv_strerror(code)); return 0; }
        (void)s->lifecycle.handle_init(); s->timer.data = s;
        (void)s->lifecycle.ready();
        code = uv_timer_start(&s->timer, [](uv_timer_t* t) { static_cast<Io*>(t->data)->finish("RPC timed out"); }, c->timeout, 0);
        if (code) s->finish(uv_strerror(code)); else s->progress(0, UV_WRITABLE);
        return 0;
    }
};
struct ExchangeOutcome { Bytes bytes; std::string error; };
using Result = ff::result_t<ExchangeOutcome, std::exception_ptr>;
struct Receiver { using value_type = Result; std::unique_ptr<Result>* result; void emplace(Result&& r) noexcept { result->reset(new(std::nothrow) Result(std::move(r))); } };
#endif
PyObject* failure(const std::exception& e) { PyErr_SetString(PyExc_RuntimeError, e.what()); return nullptr; }
PyObject* pack(PyObject*, PyObject* arg) {
    if (!PyBytes_Check(arg)) { PyErr_SetString(PyExc_TypeError, "bytes required"); return nullptr; }
    try {
        auto b = portal::rpc::detail::encode_request_values(portal::rpc::detail::symbol_id(symbol),
            portal::rpc::value::string(std::string(PyBytes_AS_STRING(arg), PyBytes_GET_SIZE(arg))));
        return PyBytes_FromStringAndSize(reinterpret_cast<const char*>(b.data()), b.size());
    } catch (const std::exception& e) { return failure(e); }
}
PyObject* unpack(PyObject*, PyObject* arg) {
    if (!PyBytes_Check(arg)) { PyErr_SetString(PyExc_TypeError, "bytes required"); return nullptr; }
    try {
        const auto* begin = reinterpret_cast<const unsigned char*>(PyBytes_AS_STRING(arg));
        auto request = portal::rpc::detail::decode_request(Bytes(begin, begin + PyBytes_GET_SIZE(arg)));
        if (request.method != portal::rpc::detail::symbol_id(symbol) || request.args.size() != 1
            || request.args[0].kind() != portal::rpc::value_kind::string) throw std::runtime_error("invalid shell RPC request");
        const auto& value = request.args[0];
        return PyBytes_FromStringAndSize(value.string_data(), value.string_size());
    } catch (const std::exception& e) { return failure(e); }
}
PyObject* respond(PyObject*, PyObject* args) {
    const char *frame, *payload; Py_ssize_t count, size;
    if (!PyArg_ParseTuple(args, "y#y#", &frame, &count, &payload, &size)) return nullptr;
    try {
        portal::rpc::router router;
        portal::rpc_backend::export_context_t ctx;
        portal::export_shell_request<std::string(std::string)>(ctx, router, [payload, size](std::string) { return std::string(payload, size); });
        auto* begin = reinterpret_cast<const unsigned char*>(frame);
        auto b = router.dispatch(Bytes(begin, begin + count));
        return PyBytes_FromStringAndSize(reinterpret_cast<const char*>(b.data()), b.size());
    } catch (const std::exception& e) { return failure(e); }
}
PyObject* response_payload(PyObject*, PyObject* arg) {
    if (!PyBytes_Check(arg)) { PyErr_SetString(PyExc_TypeError, "bytes required"); return nullptr; }
    try {
        auto* p = reinterpret_cast<const unsigned char*>(PyBytes_AS_STRING(arg));
        auto value = portal::rpc::detail::decode_response(Bytes(p,p+PyBytes_GET_SIZE(arg)));
        if (value.kind()!=portal::rpc::value_kind::string) throw std::runtime_error("Invalid shell response");
        return PyBytes_FromStringAndSize(value.string_data(),value.string_size());
    } catch(const std::exception& e) { return failure(e); }
}
#ifndef _WIN32
PyObject* exchange_frame(PyObject*, PyObject* args) {
    int fd, timeout; const char* raw; Py_ssize_t count;
    if (!PyArg_ParseTuple(args, "iy#i", &fd, &raw, &count, &timeout)) return nullptr;
    if (timeout < 1 || count < 1 || count > static_cast<Py_ssize_t>(max_frame)) {
        PyErr_SetString(PyExc_ValueError, "invalid RPC budget"); return nullptr;
    }
    Bytes frame, output;
    try { frame.assign(raw, raw + count); }
    catch (const std::exception& e) { return failure(e); }
    std::string error_text;
    auto* saved = PyEval_SaveThread();
    try {
        uv_loop_t loop{};
        if (uv_loop_init(&loop)) {
            error_text = "RPC loop initialization failed";
        } else {
            std::unique_ptr<Result> result;
            auto bp = ff::make_blueprint<Input>() | ff::await_external_async<SocketExchange>()
                | ff::then([](typename ff::extension::external_async_awaitable<SocketExchange>::async_result_type&& in) noexcept -> Result {
                    try {
                        if (in.has_error()) return Result(ff::value_tag, ExchangeOutcome{{}, "RPC exchange failed"});
                        auto s = std::move(in).value();
                        if (!s->error.empty()) return Result(ff::value_tag, ExchangeOutcome{{}, std::move(s->error)});
                        Bytes response(s->read.begin() + 4, s->read.end());
                        auto value = portal::rpc::detail::decode_response(response);
                        if (value.kind() != portal::rpc::value_kind::string) return Result(ff::value_tag, ExchangeOutcome{{}, "invalid shell RPC response"});
                        return Result(ff::value_tag, ExchangeOutcome{Bytes(value.string_data(), value.string_data() + value.string_size()), {}});
                    } catch (const std::exception& e) {
                        try { return Result(ff::value_tag, ExchangeOutcome{{}, e.what()}); } catch (...) { return Result(ff::error_tag, std::current_exception()); }
                    } catch (...) {
                        return Result(ff::error_tag, std::current_exception());
                    }
                }) | ff::end();
            auto blueprint = ff::make_lite_ptr<decltype(bp)>(std::move(bp));
            ff::flow_runner<decltype(bp), Receiver> runner(blueprint, ff::make_lite_ptr<ff::flow_controller>(), Receiver{&result});
            runner(Input{fd, std::move(frame), timeout, &loop});
            uv_run(&loop, UV_RUN_DEFAULT);
            const int close_error = uv_loop_close(&loop);
            if (close_error || !result) error_text = "RPC loop did not drain";
            else if (result->has_error()) error_text = "RPC exchange failed";
            else {
                auto outcome = std::move(*result).value();
                if (!outcome.error.empty()) error_text = std::move(outcome.error);
                else output = std::move(outcome.bytes);
            }
        }
    } catch (const std::exception& e) { error_text = e.what(); }
    catch (...) { error_text = "RPC exchange failed"; }
    PyEval_RestoreThread(saved);
    if (!error_text.empty()) {
        PyErr_SetString(PyExc_RuntimeError, error_text.c_str());
        return nullptr;
    }
    return PyBytes_FromStringAndSize(reinterpret_cast<const char*>(output.data()), output.size());
}
#endif
PyMethodDef methods[] = {
    {"loop_new", shell_transport::make_loop, METH_NOARGS, nullptr},
    {"loop_close", shell_transport::close_loop, METH_O, nullptr},
    {"channel_open", shell_transport::open_channel, METH_VARARGS, nullptr},
    {"channel_request", shell_transport::request_frame, METH_VARARGS, nullptr},
    {"channel_cancel", shell_transport::cancel_request, METH_VARARGS, nullptr},
    {"channel_send", shell_transport::send_frame, METH_VARARGS, nullptr},
    {"channel_close", shell_transport::close_channel, METH_O, nullptr},
    {"response_payload", response_payload, METH_O, nullptr},
    {"pack", pack, METH_O, nullptr}, {"unpack", unpack, METH_O, nullptr},
    { "respond", respond, METH_VARARGS, nullptr},
#ifndef _WIN32
    {"exchange", exchange_frame, METH_VARARGS, nullptr},
#endif
    {nullptr, nullptr, 0, nullptr}
};
PyModuleDef definition = {PyModuleDef_HEAD_INIT, "_pal_shell_rpc", "Portal shell RPC and FF/libuv exchange", -1, methods};
}
PyMODINIT_FUNC PyInit__pal_shell_rpc() {
    auto* module = PyModule_Create(&definition);
    if(module && (shell_reply::register_type(module) || shell_client::register_type(module))) { Py_DECREF(module); return nullptr; }
    return module;
}
