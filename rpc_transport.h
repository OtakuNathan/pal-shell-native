// Connection I/O is confined to one caller-owned libuv executor.
// Python callbacks only enqueue immutable events on their asyncio owner.
#pragma once
#include <executor/uv_executor.h>
#include <lease/lease.hpp>
#include <atomic>
#include <cstring>
#include <deque>
#include <functional>
#include <latch>
#include <map>
#include <memory>
#include <optional>
#include <variant>
#include <vector>
#include "native/domain/rpc_channel.hpp"
#include "native/domain/rpc_pending.hpp"
#include "native/io/owner_thread.hpp"
#ifdef _WIN32
#include <winsock2.h>
#else
#include <fcntl.h>
#include <sys/socket.h>
#endif

namespace shell_transport {
using Buffer = std::vector<unsigned char>;
constexpr size_t frame_limit = 1024 * 1024, queue_limit = 8 * 1024 * 1024;
struct Channel;
struct Pending;

struct RpcAwaitable {
  struct context_t {
    Pending* pending = nullptr;
  };
  using result_t = Pending*;
  static int init_ctx(context_t* c, Pending** input) noexcept {
    c->pending = *input;
    return 0;
  }
  static void destroy_ctx(context_t*) noexcept {}
  // Channel owns the node through completion and callback drain.
  static void free_result(result_t) noexcept {}
  static result_t collect(context_t* c) noexcept { return std::exchange(c->pending, nullptr); }
  static int submit(context_t*, flux_foundry::extension::external_async_callback_fp_t, void*) noexcept;
};

struct RpcReceiver {
  using value_type = flux_foundry::result_t<Pending*, std::exception_ptr>;
  Channel* channel;
  uint64_t id;
  void emplace(value_type&&) noexcept;
};

inline auto request_blueprint() {
  namespace ff = flux_foundry;
  return ff::make_blueprint<Pending*>() | ff::await_external_async<RpcAwaitable>() |
         ff::then([](typename ff::extension::external_async_awaitable<RpcAwaitable>::async_result_type&& result) -> RpcReceiver::value_type {
           if(result.has_error()) return RpcReceiver::value_type(ff::error_tag, result.error());
           auto borrowed = std::move(result).value();
           return RpcReceiver::value_type(ff::value_tag, borrowed.get());
         }) |
         ff::end();
}

struct Pending {
  uint64_t id = 0, deadline = 0;
  Buffer request, response;
  const char* error = ""; // internal literal/libuv diagnostic; read during synchronous delivery
  Channel* channel = nullptr;
  flux_foundry::extension::external_async_callback_fp_t callback = nullptr;
  void* user = nullptr;
  pal::shell::domain::RpcPendingLifecycle lifecycle;
  using Blueprint = decltype(request_blueprint());
  Blueprint blueprint = request_blueprint();
  flux_foundry::flow_controller controller;
  std::unique_ptr<Pending> retired_next;
};

void start_request(Channel*, uint64_t, Buffer, int);

struct ChannelEntry final {
  std::unique_ptr<Channel> owner;
  lease::access::exclusive_access<Channel> access;
  explicit ChannelEntry(std::unique_ptr<Channel> value);
  ChannelEntry(ChannelEntry const&) = delete;
  ChannelEntry& operator=(ChannelEntry const&) = delete;
  ~ChannelEntry();
  auto operator->() noexcept { return access.operator->(); }
};

struct Loop {
  enum class InitStage { allocation, thread, loop, executor, shutdown_timer };
  struct InitFailure {
    InitStage stage;
    int code;
    const char* diagnostic() const noexcept { return code ? uv_strerror(code) : "RPC executor allocation failed"; }
  };
  enum class PostResult { accepted, closed, capacity, allocation_failed, executor_rejected };
  using CreateOutcome = std::variant<std::unique_ptr<Loop>, InitFailure>;
  using Executor = flux_foundry::uv_executor;
  uv_loop_t loop{};
  std::optional<Executor> executor;
  uv_timer_t shutdown_timer{};
  pal::shell::io::OwnerThread thread;
  uv_thread_t loop_thread{};
  std::latch ready{1}, joined{1};
  std::optional<InitFailure> init_failure;
  flux_foundry::detail::close_gate admission;
  std::atomic<bool> joining{false}, owner_running{false};
  std::atomic<size_t> queued{0};
  std::atomic<std::uint64_t> next_channel_id{1};
  std::atomic<std::uint32_t> refs{1};
  bool started = false, shutdown_started = false, probe_timer_active = false;
  std::map<std::uint64_t, ChannelEntry> channels;

private:
  struct Uninitialized {};
  explicit Loop(Uninitialized) noexcept {}
  void run() noexcept {
    loop_thread = uv_thread_self();
    owner_running.store(true, std::memory_order_release);
    if(const int code = uv_loop_init(&loop)) {
      init_failure = InitFailure{InitStage::loop, code};
      owner_running.store(false, std::memory_order_release);
      ready.count_down();
      return;
    }
    try {
      executor.emplace(std::nothrow, &loop, 1024);
    } catch(const std::bad_alloc&) { init_failure = InitFailure{InitStage::allocation, 0}; }
    if(!init_failure && executor->error()) init_failure = InitFailure{InitStage::executor, executor->error()};
    if(!init_failure) {
      if(const int code = uv_timer_init(&loop, &shutdown_timer)) init_failure = InitFailure{InitStage::shutdown_timer, code};
      else shutdown_timer.data = this;
    }
    if(init_failure) {
      if(executor) executor->close();
      uv_run(&loop, UV_RUN_DEFAULT);
      if(uv_loop_close(&loop)) std::terminate();
      owner_running.store(false, std::memory_order_release);
      ready.count_down();
      return;
    }
    ready.count_down();
    uv_run(&loop, UV_RUN_DEFAULT);
    owner_running.store(false, std::memory_order_release);
    if(uv_loop_close(&loop)) std::terminate();
  }
  std::optional<InitFailure> initialize() noexcept {
    if(auto failure = thread.start([](void* value) { static_cast<Loop*>(value)->run(); }, this)) return InitFailure{InitStage::thread, failure->code};
    ready.wait();
    if(init_failure) {
      thread.join();
      return init_failure;
    }
    started = true;
    return std::nullopt;
  }
  void execute(std::function<void()>& fn) noexcept;
  void poll_shutdown() noexcept;
  void enqueue_shutdown() noexcept {
    Executor::task_t task([this]() noexcept { poll_shutdown(); });
    if(executor->try_dispatch_batch(&task, 1) != 1) std::terminate();
  }

public:
  Loop() {
    if(auto failure = initialize()) throw std::runtime_error(failure->diagnostic());
  }
  static CreateOutcome create() noexcept {
    std::unique_ptr<Loop> owner(new(std::nothrow) Loop(Uninitialized{}));
    if(!owner) return InitFailure{InitStage::allocation, 0};
    if(auto failure = owner->initialize()) return *failure;
    return owner;
  }
  bool on_owner_thread() const noexcept {
    if(!started || !owner_running.load(std::memory_order_acquire)) return false;
    auto caller = uv_thread_self();
    return uv_thread_equal(&caller, &loop_thread) != 0;
  }
  PostResult try_post(std::function<void()> fn) noexcept {
    if(!admission.try_acquire()) return PostResult::closed;
    if(queued.fetch_add(1, std::memory_order_relaxed) >= 256) {
      queued.fetch_sub(1, std::memory_order_relaxed);
      admission.release();
      return PostResult::capacity;
    }
    try {
      Executor::task_t task([this, fn = std::move(fn)]() mutable noexcept {
        queued.fetch_sub(1, std::memory_order_relaxed);
        execute(fn);
        admission.release();
      });
      if(executor->try_dispatch_batch(&task, 1) == 1) return PostResult::accepted;
    } catch(...) {
      queued.fetch_sub(1, std::memory_order_relaxed);
      admission.release();
      return PostResult::allocation_failed;
    }
    queued.fetch_sub(1, std::memory_order_relaxed);
    admission.release();
    return PostResult::executor_rejected;
  }
  void post(std::function<void()> fn) {
    switch(try_post(std::move(fn))) {
    case PostResult::accepted: return;
    case PostResult::closed: throw std::runtime_error("RPC executor closed");
    case PostResult::capacity: throw std::runtime_error("RPC ingress capacity exceeded");
    case PostResult::allocation_failed: throw std::runtime_error("RPC ingress allocation failed");
    case PostResult::executor_rejected: throw std::runtime_error("RPC executor rejected ingress");
    }
    std::terminate();
  }
  ChannelEntry* find_channel(std::uint64_t id) noexcept {
    auto found = channels.find(id);
    return found == channels.end() ? nullptr : &found->second;
  }
  ChannelEntry* add_channel(std::uint64_t id, std::unique_ptr<Channel> channel) {
    auto [it, inserted] = channels.try_emplace(id, std::move(channel));
    if(!inserted) std::terminate();
    return &it->second;
  }
  void erase_channel(std::uint64_t id) noexcept { channels.erase(id); }
  bool close() noexcept;
  ~Loop() {
    if(!close()) std::terminate();
  }
};

// Single-atomic intrusive lifetime owner for Loop across PyCapsule finalizers.
class LoopRef final {
  Loop* value_ = nullptr;

public:
  LoopRef() noexcept = default;
  explicit LoopRef(std::unique_ptr<Loop> owned) noexcept : value_(owned.release()) {}
  LoopRef(LoopRef const& other) noexcept : value_(other.value_) {
    if(value_) value_->refs.fetch_add(1, std::memory_order_relaxed);
  }
  LoopRef(LoopRef&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
  LoopRef& operator=(LoopRef other) noexcept {
    std::swap(value_, other.value_);
    return *this;
  }
  ~LoopRef() {
    if(value_ && value_->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete value_;
  }
  Loop* get() const noexcept { return value_; }
  Loop* operator->() const noexcept { return value_; }
  explicit operator bool() const noexcept { return value_ != nullptr; }
};

struct Channel {
  Loop* owner;
  std::uint64_t channel_id;
  uv_os_sock_t fd;
  PyObject* callback;
  uv_poll_t poll{};
  uv_timer_t timer{}, requests_timer{};
  bool listening = false;
  bool poll_ready = false, timer_ready = false, requests_ready = false;
  pal::shell::domain::RpcChannelLifecycle lifecycle;
  const char* close_reason = ""; // internal literal/libuv diagnostics only
  std::map<uint64_t, std::unique_ptr<Pending>> requests;
  std::unique_ptr<Pending> retired;
  Buffer input;
  size_t expected = 4, queued_bytes = 0;
  struct Write {
    Buffer bytes;
    size_t offset = 0;
  };
  std::deque<Write> writes;

  Channel(Loop* o, std::uint64_t id, uv_os_sock_t f, PyObject* c) : owner(o), channel_id(id), fd(f), callback(c) { Py_INCREF(callback); }
  Channel(Channel const&) = delete;
  Channel& operator=(Channel const&) = delete;
  ~Channel() {
    auto g = PyGILState_Ensure();
    Py_DECREF(callback);
    PyGILState_Release(g);
  }

  void event(const char* kind, Buffer bytes = {}, const char* error = "") {
    auto g = PyGILState_Ensure();
    auto* value = PyObject_CallFunction(callback, "sy#s", kind, bytes.data(), static_cast<Py_ssize_t>(bytes.size()), error);
    if(!value) { PyErr_WriteUnraisable(callback); } else Py_DECREF(value);
    PyGILState_Release(g);
  }

  void finish(const char* reason) noexcept {
    if(lifecycle.closing_or_closed()) return;
    close_reason = reason;
    if(!lifecycle.begin_close()) std::terminate();
    writes.clear();
    input.clear();
    queued_bytes = 0;
    auto pending = std::move(requests);
    requests.clear();
    for(auto& item : pending) complete(std::move(item.second), {}, reason);
    if(lifecycle.closed()) {
      auto* loop_owner = owner;
      const auto id = channel_id;
      drain_retired();
      event("closed", {}, close_reason);
      loop_owner->erase_channel(id);
      return;
    }
    auto done = [](uv_handle_t* h) {
      auto* raw = static_cast<Channel*>(h->data);
      if(!raw->lifecycle.handle_closed()) std::terminate();
      if(raw->lifecycle.closed()) {
        auto* loop_owner = raw->owner;
        const auto id = raw->channel_id;
        raw->drain_retired();
        raw->event("closed", {}, raw->close_reason);
        loop_owner->erase_channel(id);
      }
    };
    if(poll_ready) {
      uv_poll_stop(&poll);
      uv_close(reinterpret_cast<uv_handle_t*>(&poll), done);
    }
    if(timer_ready) {
      uv_timer_stop(&timer);
      uv_close(reinterpret_cast<uv_handle_t*>(&timer), done);
    }
    if(requests_ready) {
      uv_timer_stop(&requests_timer);
      uv_close(reinterpret_cast<uv_handle_t*>(&requests_timer), done);
    }
  }

  void start() {
    int code = uv_poll_init_socket(&owner->loop, &poll, fd);
    if(code) {
      finish(uv_strerror(code));
      return;
    }
    poll_ready = true;
    poll.data = this;
    if(!lifecycle.handle_init()) std::terminate();
    code = uv_timer_init(&owner->loop, &timer);
    if(code) {
      finish(uv_strerror(code));
      return;
    }
    timer_ready = true;
    timer.data = this;
    if(!lifecycle.handle_init()) std::terminate();
    code = uv_timer_init(&owner->loop, &requests_timer);
    if(code) {
      finish(uv_strerror(code));
      return;
    }
    requests_ready = true;
    requests_timer.data = this;
    if(!lifecycle.handle_init()) std::terminate();
    if(!lifecycle.ready()) std::terminate();
    arm();
  }

  void arm() {
    if(!lifecycle.open()) return;
    int code = uv_poll_start(&poll, UV_READABLE | (writes.empty() ? 0 : UV_WRITABLE), [](uv_poll_t* p, int s, int events) {
      static_cast<Channel*>(p->data)->progress(s, events);
    });
    if(code) finish(uv_strerror(code));
  }

  static bool again() {
#ifdef _WIN32
    auto e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINTR;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
  }

  void send(Buffer bytes) {
    if(!lifecycle.open()) return;
    if(bytes.empty() || bytes.size() > frame_limit || queued_bytes + bytes.size() + 4 > queue_limit) {
      finish("RPC send queue capacity exceeded");
      return;
    }
    size_t n = bytes.size();
    Buffer frame{(unsigned char)(n >> 24), (unsigned char)(n >> 16), (unsigned char)(n >> 8), (unsigned char)n};
    frame.insert(frame.end(), bytes.begin(), bytes.end());
    queued_bytes += frame.size();
    writes.push_back({std::move(frame), 0});
    arm();
  }

  void drain_retired() noexcept {
    while(retired) {
      auto node = std::move(retired);
      retired = std::move(node->retired_next);
    }
  }

  void arm_requests() {
    if(!lifecycle.open()) return;
    const int code = uv_timer_start(&requests_timer, [](uv_timer_t* t) { static_cast<Channel*>(t->data)->tick(); }, 1, 10);
    if(code) finish(uv_strerror(code));
  }

  void response_event(uint64_t id, Buffer response, const char* error) noexcept {
    auto g = PyGILState_Ensure();
    auto* bytes = PyBytes_FromStringAndSize(nullptr, static_cast<Py_ssize_t>(response.size() + 8));
    PyObject* value = nullptr;
    if(bytes) {
      auto* data = PyBytes_AS_STRING(bytes);
      for(int i = 0; i < 8; ++i) data[i] = static_cast<char>(id >> ((7 - i) * 8));
      if(!response.empty()) std::memcpy(data + 8, response.data(), response.size());
      value = PyObject_CallFunction(callback, "sOs", "response", bytes, error);
      Py_DECREF(bytes);
    }
    if(!value) PyErr_WriteUnraisable(callback);
    else Py_DECREF(value);
    PyGILState_Release(g);
  }

  void tick() {
    drain_retired();
    uv_update_time(&owner->loop);
    const auto now = uv_now(&owner->loop);
    for(auto it = requests.begin(); it != requests.end();) {
      if(it->second->deadline > now) {
        ++it;
        continue;
      }
      auto node = std::move(it->second);
      it = requests.erase(it);
      complete(std::move(node), {}, "RPC response timed out");
    }
    if(requests.empty() && !retired) uv_timer_stop(&requests_timer);
  }

  void complete(std::unique_ptr<Pending> node, Buffer response, const char* error) noexcept {
    if(!node || !node->lifecycle.settle()) std::terminate();
    node->response = std::move(response);
    node->error = error;
    auto* borrowed = node.get();
    node->retired_next = std::move(retired);
    retired = std::move(node);
    if(borrowed->callback) borrowed->callback(borrowed->user);
    else {
      if(!borrowed->lifecycle.deliver()) std::terminate();
      response_event(borrowed->id, {}, error);
    }
  }

  void fail_request(uint64_t id, const char* reason) noexcept {
    auto found = requests.find(id);
    if(found == requests.end()) return;
    auto node = std::move(found->second);
    requests.erase(found);
    complete(std::move(node), {}, reason);
  }

  void submit(Pending* node) {
    Buffer frame;
    if(node->id)
      for(int i = 7; i >= 0; --i) frame.push_back(static_cast<unsigned char>(node->id >> (i * 8)));
    frame.insert(frame.end(), node->request.begin(), node->request.end());
    send(std::move(frame));
  }

  void cancel(uint64_t id) { fail_request(id, "RPC request cancelled"); }

  void progress(int status, int flags) {
    try {
      if(status < 0) {
        finish(uv_strerror(status));
        return;
      }
      if(listening) {
        for(int round = 0; round < 16; ++round) {
          auto client = ::accept(fd, nullptr, nullptr);
          if(client == static_cast<uv_os_sock_t>(-1)) {
            if(!again()) finish("RPC accept failed");
            break;
          }
#ifdef _WIN32
          SetHandleInformation(reinterpret_cast<HANDLE>(client), HANDLE_FLAG_INHERIT, 0);
#else
          fcntl(client, F_SETFD, FD_CLOEXEC);
#endif
          Buffer value;
          auto number = static_cast<uint64_t>(client);
          for(int i = 7; i >= 0; --i) value.push_back(static_cast<unsigned char>(number >> (i * 8)));
          event("accepted", std::move(value));
        }
        return;
      }
      if(flags & UV_WRITABLE) {
        for(int round = 0; round < 16 && !writes.empty(); ++round) {
          auto& w = writes.front();
#ifdef MSG_NOSIGNAL
          constexpr int send_flags = MSG_NOSIGNAL;
#else
          constexpr int send_flags = 0;
#endif
          auto n = ::send(fd, reinterpret_cast<const char*>(w.bytes.data() + w.offset), static_cast<int>(w.bytes.size() - w.offset), send_flags);
          if(n < 0) {
            if(!again()) finish("RPC send failed");
            break;
          }
          if(!n) break;
          w.offset += n;
          queued_bytes -= n;
          if(w.offset == w.bytes.size()) writes.pop_front();
        }
      }
      if(lifecycle.open() && (flags & UV_READABLE)) {
        for(int round = 0; round < 16; ++round) {
          unsigned char b[65536];
          auto n = ::recv(fd, reinterpret_cast<char*>(b), static_cast<int>(std::min(sizeof(b), expected - input.size())), 0);
          if(n == 0) {
            finish("RPC peer closed");
            break;
          }
          if(n < 0) {
            if(!again()) finish("RPC receive failed");
            break;
          }
          if(input.empty())
            uv_timer_start(&timer, [](uv_timer_t* t) { static_cast<Channel*>(t->data)->finish("RPC incomplete frame timed out"); }, 30000, 0);
          input.insert(input.end(), b, b + n);
          if(expected == 4 && input.size() == 4) {
            size_t size = (size_t(input[0]) << 24) | (size_t(input[1]) << 16) | (size_t(input[2]) << 8) | input[3];
            if(!size || size > frame_limit) {
              finish("RPC invalid frame length");
              break;
            }
            expected = size + 4;
          } else if(input.size() == expected) {
            Buffer frame(input.begin() + 4, input.end());
            input.clear();
            expected = 4;
            uv_timer_stop(&timer);
            uint64_t id = 0;
            const bool legacy = frame.size() >= 4 && (std::equal(frame.begin(), frame.begin() + 4, "DRPR") || std::equal(frame.begin(), frame.begin() + 4, "DRPC"));
            if(!legacy && frame.size() < 9) {
              finish("RPC invalid request envelope");
              break;
            }
            if(!legacy)
              for(int i = 0; i < 8; ++i) id = (id << 8) | frame[i];
            auto found = requests.find(id);
            if(found != requests.end()) {
              Buffer response = legacy ? std::move(frame) : Buffer(frame.begin() + 8, frame.end());
              auto p = std::move(found->second);
              requests.erase(found);
              complete(std::move(p), std::move(response), "");
            } else event("frame", std::move(frame));
          }
        }
      }
      arm();
    } catch(...) { finish("RPC I/O failure"); }
  }
};

inline ChannelEntry::ChannelEntry(std::unique_ptr<Channel> value) : owner(std::move(value)), access(lease::access::make_rw(*owner)) {}
inline ChannelEntry::~ChannelEntry() = default;

inline int RpcAwaitable::submit(context_t* c, flux_foundry::extension::external_async_callback_fp_t cb, void* user) noexcept {
  auto* node = c->pending;
  node->callback = cb;
  node->user = user;
  try {
    node->channel->submit(node);
  } catch(...) { node->channel->fail_request(node->id, "RPC request allocation failed"); }
  return 0;
}

inline void RpcReceiver::emplace(value_type&& result) noexcept {
  if(result.has_error()) {
    auto found = channel->requests.find(id);
    if(found != channel->requests.end()) {
      auto node = std::move(found->second);
      channel->requests.erase(found);
      if(!node->lifecycle.settle() || !node->lifecycle.deliver()) std::terminate();
      node->retired_next = std::move(channel->retired);
      channel->retired = std::move(node);
    }
    channel->response_event(id, {}, "RPC await failed");
    return;
  }
  auto* node = std::move(result).value();
  if(!node || !node->lifecycle.deliver()) std::terminate();
  channel->response_event(id, std::move(node->response), node->error);
}

inline void start_request(Channel* channel, uint64_t id, Buffer frame, int timeout) {
  if(!channel->lifecycle.open()) {
    channel->response_event(id, {}, "RPC channel closed before send");
    return;
  }
  if(channel->requests.size() >= 32 || channel->requests.count(id) || channel->queued_bytes + frame.size() + 12 > queue_limit) {
    channel->response_event(id, {}, "RPC capacity exceeded before send");
    return;
  }
  try {
    auto node = std::make_unique<Pending>();
    node->id = id;
    node->request = std::move(frame);
    node->channel = channel;
    uv_update_time(&channel->owner->loop);
    node->deadline = uv_now(&channel->owner->loop) + static_cast<uint64_t>(timeout);
    auto* borrowed = node.get();
    channel->requests.emplace(id, std::move(node));
    using BP = Pending::Blueprint;
    using View = decltype(flux_foundry::runner_impl::borrow_blueprint(static_cast<BP*>(nullptr)));
    flux_foundry::flow_runner<BP, RpcReceiver, flux_foundry::flow_controller*, View> runner(
        flux_foundry::runner_impl::borrow_blueprint(&borrowed->blueprint), &borrowed->controller, RpcReceiver{channel, id});
    if(!runner(borrowed)) channel->fail_request(id, "RPC await failed");
  } catch(...) {
    if(channel->requests.count(id)) channel->fail_request(id, "RPC request allocation failed");
    else channel->response_event(id, {}, "RPC request allocation failed");
  }
  channel->arm_requests();
}

inline void Loop::execute(std::function<void()>& fn) noexcept {
  try {
    fn();
  } catch(...) {
    std::vector<std::uint64_t> ids;
    ids.reserve(channels.size());
    for(auto const& [id, entry] : channels) ids.push_back(id);
    for(auto id : ids)
      if(auto* ch = find_channel(id)) (*ch)->finish("RPC executor task failed");
  }
}

inline void Loop::poll_shutdown() noexcept {
  if(shutdown_started) return;
  if(!admission.drained()) {
    if(!probe_timer_active) {
      const auto code = uv_timer_start(&shutdown_timer, [](uv_timer_t* timer) { static_cast<Loop*>(timer->data)->poll_shutdown(); }, 1, 1);
      if(!code) probe_timer_active = true;
      else enqueue_shutdown();
    }
    return;
  }
  shutdown_started = true;
  std::vector<std::uint64_t> ids;
  ids.reserve(channels.size());
  for(auto const& [id, entry] : channels) ids.push_back(id);
  for(auto id : ids)
    if(auto* ch = find_channel(id)) (*ch)->finish("RPC executor closed");
  uv_timer_stop(&shutdown_timer);
  uv_close(reinterpret_cast<uv_handle_t*>(&shutdown_timer), nullptr);
  executor->close();
}

inline bool Loop::close() noexcept {
  if(!started) return true;
  if(on_owner_thread()) return false;
  if(admission.request_close()) enqueue_shutdown();
  if(!joining.exchange(true, std::memory_order_acq_rel)) {
    thread.join();
    auto retired_channels = std::move(channels);
    channels.clear();
    joined.count_down();
    retired_channels.clear();
  } else joined.wait();
  return true;
}

struct Handle {
  LoopRef loop;
  std::uint64_t channel_id;
};

inline LoopRef get_loop(PyObject* p) {
  auto* v = static_cast<LoopRef*>(PyCapsule_GetPointer(p, "shell.rpc.loop"));
  if(!v) throw std::runtime_error("Invalid RPC executor");
  return *v;
}

inline Handle get_channel(PyObject* p) {
  auto* v = static_cast<Handle*>(PyCapsule_GetPointer(p, "shell.rpc.channel"));
  if(!v) throw std::runtime_error("Invalid RPC channel");
  return *v;
}

inline PyObject* make_loop(PyObject*, PyObject*) {
  try {
    auto outcome = Loop::create();
    if(auto* failure = std::get_if<Loop::InitFailure>(&outcome)) {
      PyErr_SetString(PyExc_RuntimeError, failure->diagnostic());
      return nullptr;
    }
    auto holder = std::make_unique<LoopRef>(std::move(std::get<std::unique_ptr<Loop>>(outcome)));
    auto* capsule = PyCapsule_New(holder.get(), "shell.rpc.loop", [](PyObject* p) {
      auto* value = static_cast<LoopRef*>(PyCapsule_GetPointer(p, "shell.rpc.loop"));
      auto* saved = PyEval_SaveThread();
      if(!(*value)->on_owner_thread()) (*value)->close();
      delete value;
      PyEval_RestoreThread(saved);
    });
    if(capsule) holder.release();
    return capsule;
  } catch(const std::exception& e) {
    PyErr_SetString(PyExc_RuntimeError, e.what());
    return nullptr;
  }
}

inline PyObject* open_channel(PyObject*, PyObject* args) {
  PyObject *p, *callback;
  unsigned long long fd;
  int listening = 0;
  if(!PyArg_ParseTuple(args, "OKO|p", &p, &fd, &callback, &listening)) return nullptr;
  if(!PyCallable_Check(callback)) {
    PyErr_SetString(PyExc_TypeError, "callback required");
    return nullptr;
  }
  try {
    auto loop = get_loop(p);
    if(!loop) throw std::runtime_error("invalid RPC loop");
    const auto channel_id = loop->next_channel_id.fetch_add(1, std::memory_order_relaxed);
    auto holder = std::make_unique<Handle>(Handle{loop, channel_id});
    auto* capsule = PyCapsule_New(holder.get(), "shell.rpc.channel", [](PyObject* cap) {
      auto* h = static_cast<Handle*>(PyCapsule_GetPointer(cap, "shell.rpc.channel"));
      try {
        const auto id = h->channel_id;
        auto loop_ref = h->loop;
        loop_ref->post([loop_ref, id] {
          if(auto* ch = loop_ref->find_channel(id)) (*ch)->finish("RPC channel released");
        });
      } catch(...) {}
      auto* saved = PyEval_SaveThread();
      delete h;
      PyEval_RestoreThread(saved);
    });
    if(!capsule) return nullptr;
    holder.release();
    Py_INCREF(callback);
    try {
      loop->post([loop, channel_id, fd = static_cast<uv_os_sock_t>(fd), callback, listening]() noexcept {
        try {
          auto ch = std::make_unique<Channel>(loop.get(), channel_id, fd, callback);
          ch->listening = listening != 0;
          {
            auto g = PyGILState_Ensure();
            Py_DECREF(callback);
            PyGILState_Release(g);
          }
          auto* owned = loop->add_channel(channel_id, std::move(ch));
          (*owned)->start();
        } catch(...) {
          auto g = PyGILState_Ensure();
          auto* value = PyObject_CallFunction(callback, "sy#s", "closed", "", static_cast<Py_ssize_t>(0), "RPC channel allocation failed");
          if(!value) PyErr_WriteUnraisable(callback);
          else Py_DECREF(value);
          Py_DECREF(callback);
          PyGILState_Release(g);
        }
      });
    } catch(...) {
      Py_DECREF(callback);
      Py_DECREF(capsule);
      throw;
    }
    return capsule;
  } catch(const std::exception& e) {
    PyErr_SetString(PyExc_RuntimeError, e.what());
    return nullptr;
  }
}

inline PyObject* send_frame(PyObject*, PyObject* args) {
  PyObject* p;
  const char* data;
  Py_ssize_t length;
  if(!PyArg_ParseTuple(args, "Oy#", &p, &data, &length)) return nullptr;
  try {
    auto h = get_channel(p);
    Buffer bytes(data, data + length);
    h.loop->post([loop = h.loop, id = h.channel_id, bytes = std::move(bytes)]() mutable {
      if(auto* ch = loop->find_channel(id)) (*ch)->send(std::move(bytes));
    });
    Py_RETURN_NONE;
  } catch(const std::exception& e) {
    PyErr_SetString(PyExc_RuntimeError, e.what());
    return nullptr;
  }
}

inline PyObject* request_frame(PyObject*, PyObject* args) {
  PyObject* p;
  const char* data;
  Py_ssize_t count;
  unsigned long long id;
  int timeout;
  if(!PyArg_ParseTuple(args, "OKy#i", &p, &id, &data, &count, &timeout)) return nullptr;
  if(count < 1 || count > static_cast<Py_ssize_t>(frame_limit - 8) || timeout < 1) {
    PyErr_SetString(PyExc_ValueError, "Invalid RPC request limits");
    return nullptr;
  }
  try {
    auto h = get_channel(p);
    Buffer bytes(data, data + count);
    h.loop->post([loop = h.loop, cid = h.channel_id, id, bytes = std::move(bytes), timeout]() mutable {
      if(auto* ch = loop->find_channel(cid)) start_request(ch->owner.get(), id, std::move(bytes), timeout);
    });
    Py_RETURN_NONE;
  } catch(const std::exception& e) {
    PyErr_SetString(PyExc_RuntimeError, e.what());
    return nullptr;
  }
}

inline PyObject* cancel_request(PyObject*, PyObject* args) {
  PyObject* p;
  unsigned long long id;
  if(!PyArg_ParseTuple(args, "OK", &p, &id)) return nullptr;
  try {
    auto h = get_channel(p);
    h.loop->post([loop = h.loop, cid = h.channel_id, id] {
      if(auto* ch = loop->find_channel(cid)) (*ch)->cancel(id);
    });
    Py_RETURN_NONE;
  } catch(const std::exception& e) {
    PyErr_SetString(PyExc_RuntimeError, e.what());
    return nullptr;
  }
}

inline PyObject* close_channel(PyObject*, PyObject* p) {
  try {
    auto h = get_channel(p);
    h.loop->post([loop = h.loop, cid = h.channel_id] {
      if(auto* ch = loop->find_channel(cid)) (*ch)->finish("RPC channel closed");
    });
    Py_RETURN_NONE;
  } catch(const std::exception& e) {
    PyErr_SetString(PyExc_RuntimeError, e.what());
    return nullptr;
  }
}

inline PyObject* close_loop(PyObject*, PyObject* p) {
  try {
    auto loop = get_loop(p);
    if(loop->on_owner_thread()) throw std::runtime_error("RPC executor cannot join its callback thread");
    auto* saved = PyEval_SaveThread();
    const bool closed = loop->close();
    PyEval_RestoreThread(saved);
    if(!closed) throw std::runtime_error("RPC executor join rejected");
    Py_RETURN_NONE;
  } catch(const std::exception& e) {
    PyErr_SetString(PyExc_RuntimeError, e.what());
    return nullptr;
  }
}
} // namespace shell_transport
