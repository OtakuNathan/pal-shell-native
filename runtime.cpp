#include "runtime.h"
#ifdef PAL_FORK_IMAGE
#include <sys/socket.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#define SM_DEF "bash_fork/job.inc"
#include <jacquard/machine.hpp>
#undef SM_DEF
using Job = jacquard::BashJob;
struct JobReceipt {
    Job::State phase = Job::State::Running;
    bool accept(Job::Event event) noexcept {
        for (auto edge : Job::Tab::kEdges) {
            if (edge.from == phase && edge.event == event) {
                phase = edge.to;
                return true;
            }
        }
        return false;
    }
};
#endif
#include <string_view>
#include <cstdlib>
#include "bash_pool.h"
#include "input_file.h"
#include "session_lifecycle.h"
#ifdef _WIN32
#include "output_windows.h"
#else
#include "output_files.h"
#endif
#include "process_posix.h"
#include <executor/uv_executor.h>
#include <flow/flow.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <deque>
#include <fcntl.h>
#include <future>
#ifdef _WIN32
#include <filesystem>
#endif
#include <map>
#include <mutex>
#include <set>
#include <signal.h>
#include <stdexcept>
#ifndef _WIN32
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#else
#include <io.h>
#ifndef SIGKILL
#define SIGKILL 9
#endif
#endif

namespace portal::pal_shell {
namespace ff = flux_foundry;
using UvExecutor = flux_foundry::uv_executor;
static std::atomic<id_t> next_id{1};

struct Engine::Impl {
    static thread_local Impl* delivering;
    struct Session;
    struct ProcessAwaitable;
    struct Poll {
#ifdef _WIN32
        uv_timer_t handle{};
#else
        uv_poll_t handle{};
#endif
        std::shared_ptr<Session> session; int fd; bool error;
    };
    enum class TimerKind { wait, deadline, kill, receipt, watch };
    struct Timer {
        uv_timer_t handle{};
        std::shared_ptr<Session> session;
        TimerKind kind;
        id_t request;
        bool initial;
        id_t generation = 0;
    };
    struct Session {
        Impl* owner;
        id_t id;
        std::string shell, command, cwd, reason, error;
        bool tty = false, exposed = false, delivered = false, exit_seen = false, settled = false;
        bool flow_done = false, finished = false;
        bool result_delivered = false;
        bool allow_privilege = false;
        SessionLifecycle lifecycle;
        id_t event_sequence = 0, finished_at = 0;
        int wait_ms = 0, timeout_ms = 0, returncode = 0, signal = 0, inline_limit = 0;
        id_t output_limit = 0, captured = 0;
        bool truncated = false;
        pid_t pid = -1;
#ifdef PAL_FORK_IMAGE
        int custody = -1, job_fd = -1, parent_fd = -1;
        JobReceipt receipt;
        uv_poll_t* receipt_poll = nullptr;
        void release_job() noexcept {
            for (auto fd : {std::exchange(custody, -1), std::exchange(job_fd, -1), std::exchange(parent_fd, -1)})
                if (fd >= 0) ::close(fd);
        }
        int child_status = 0;
        std::size_t receipt_bytes = 0;
        bool delegated = false, confirmed = false;
#endif
        id_t initial_request;
        std::unique_ptr<OutputFiles> files;
        std::string input;
        std::optional<std::string> stdin_text;
        Poll* output = nullptr;
        Poll* errors = nullptr;
        std::vector<Timer*> timers;
        std::thread waiter;
        ff::lite_ptr<ff::flow_controller> controller = ff::make_lite_ptr<ff::flow_controller>();
        ProcessAwaitable* awaitable = nullptr;
        explicit Session(Impl* owner_, id_t request) : owner(owner_), id(owner_->allocate_id()), initial_request(request) {}
    };
    using Result = ff::result_t<int, std::exception_ptr>;
    struct ProcessAwaitable final : ff::awaitable_base<ProcessAwaitable, int, std::exception_ptr> {
        using async_result_type = Result;
        std::shared_ptr<Session> session;
        explicit ProcessAwaitable(ff::result_t<std::shared_ptr<Session>, std::exception_ptr>&& value)
            : session(std::move(value).value()) {}
        int submit() noexcept {
            retain();
            session->awaitable = this;
            try { session->owner->spawn(session); }
            catch (const std::exception& e) {
                session->error = e.what();
                session->awaitable = nullptr;
                session->settled = true;
                release();
                return -1;
            }
            return 0;
        }
        void cancel() noexcept { session->owner->request_stop(session); }
    };
    struct Receiver {
        using value_type = Result;
        std::shared_ptr<Session> session;
        void emplace(Result&&) noexcept {
            session->flow_done = true;
            session->owner->complete(session);
        }
    };

    using Blueprint = decltype(ff::make_blueprint<std::shared_ptr<Session>>()
        | ff::via(static_cast<UvExecutor*>(nullptr))
        | ff::await<ProcessAwaitable>(static_cast<UvExecutor*>(nullptr)) | ff::end());

    uv_loop_t loop{};
    UvExecutor* executor = nullptr; // Constructed and closed on its owning loop thread.
    ff::lite_ptr<Blueprint> blueprint; // Immutable graph; executor belongs to this runtime.
    std::thread reactor;
    std::mutex ingress;
    bool closed = false, stopping = false;
    // External requests cannot consume the slots needed by process completions,
    // FF continuations (at most 32 live sessions), and shutdown.
    static constexpr unsigned ingress_capacity = 256;
    static constexpr unsigned executor_capacity = 1024;
    std::atomic<unsigned> queued{0};
    std::atomic<int> notification_errors{0};
    std::function<void(const Event&)> notifier;
    std::map<id_t, std::shared_ptr<Session>> sessions;
    std::deque<id_t> completed;
    std::set<id_t> write_leases;
    unsigned completed_capacity;

    std::atomic<id_t> generation_id;
    const id_t end_id;
    const std::string output_dir;
#if defined(__linux__) || defined(PAL_FORK_IMAGE)
    BashPool bash_pool;
#endif

    id_t allocate_id() {
        if (!end_id) return next_id++;
        const auto id = generation_id.fetch_add(1);
        if (id >= end_id) throw std::runtime_error("local engine ID range exhausted");
        return id;
    }

    explicit Impl(unsigned capacity, id_t first, id_t end, std::string directory, unsigned warm_bash)
        : completed_capacity(capacity), generation_id(first), end_id(end), output_dir(std::move(directory))
#if defined(__linux__) || defined(PAL_FORK_IMAGE)
        , bash_pool(warm_bash)
#endif
    {
        (void)warm_bash;
        if (capacity < 1 || capacity > 32) throw std::invalid_argument("completed capacity must be 1..32");
        std::promise<void> ready;
        auto started = ready.get_future();
        reactor = std::thread([this, &ready] {
            bool announced = false;
            try {
                if (uv_loop_init(&loop)) throw std::runtime_error("uv_loop_init failed");
                UvExecutor local(&loop, executor_capacity);
                executor = &local;
                auto bp = ff::make_blueprint<std::shared_ptr<Session>>()
                    | ff::via(executor) | ff::await<ProcessAwaitable>(executor) | ff::end();
                blueprint = ff::make_lite_ptr<Blueprint>(std::move(bp));
                announced = true;
                ready.set_value();
                uv_run(&loop, UV_RUN_DEFAULT);
#ifdef PAL_FORK_IMAGE
                bash_pool.close_monitor();
                uv_run(&loop, UV_RUN_NOWAIT);
#endif
                executor = nullptr;
                if (uv_loop_close(&loop)) std::terminate();
            } catch (...) {
                if (announced) std::terminate(); // Constructor no longer owns the promise.
                ready.set_exception(std::current_exception());
            }
        });
        try { started.get(); } catch (...) { reactor.join(); throw; }
    }
    ~Impl() { shutdown(); }

    void emit(Event event) {
        delivering = this;
        try { if (notifier) notifier(event); }
        catch (...) { ++notification_errors; }
        delivering = nullptr;
    }
    void fail(id_t request, const std::string& error) {
        Event event; event.request = request; event.status = "rejected"; event.error = error;
        emit(std::move(event));
    }
    template<class F> void post(id_t request, F work) {
        std::lock_guard<std::mutex> lock(ingress);
        if (closed) throw std::runtime_error("shell runtime is closed");
        if (!notifier) throw std::runtime_error("bind a callback before submitting work");
        if (queued.load(std::memory_order_relaxed) >= ingress_capacity)
            throw std::runtime_error("shell request queue capacity exceeded");
        ff::task_wrapper_sbo task([this, request, work = std::move(work)]() noexcept {
            queued.fetch_sub(1, std::memory_order_relaxed);
            try { work(); } catch (const std::exception& e) { fail(request, e.what()); }
        });
        queued.fetch_add(1, std::memory_order_relaxed);
        if (!executor->try_dispatch(std::move(task))) {
            queued.fetch_sub(1, std::memory_order_relaxed);
            throw std::runtime_error("shell executor admission closed");
        }
    }
    std::shared_ptr<Session> lookup(id_t id) {
        const auto found = sessions.find(id);
        if (found == sessions.end() || !found->second->exposed)
            throw std::runtime_error("invalid_session: unknown or retired runtime/session");
        return found->second;
    }
    id_t now() { uv_update_time(&loop); return uv_now(&loop); }
    void cancel_timer(const std::shared_ptr<Session>& s, TimerKind kind) {
        for (auto* t : std::vector<Timer*>(s->timers)) if (t->kind == kind) close_timer(t);
    }
    void reset_deadline(const std::shared_ptr<Session>& s) {
        cancel_timer(s, TimerKind::deadline);
        const auto clock = now();
        if (s->lifecycle.deadline) timer(s, TimerKind::deadline, s->lifecycle.deadline > clock ? s->lifecycle.deadline - clock : 0);
    }
    Event snapshot(const std::shared_ptr<Session>& s, id_t request, bool initial = false) {
        Event event;
        event.request = request;
        event.session = initial && s->finished ? 0 : s->id;
        event.tty = s->tty;
        const auto clock = s->finished ? s->finished_at : now();
        event.event_sequence = s->event_sequence;
        event.watch_generation = s->lifecycle.generation;
        event.watching = s->lifecycle.watching;
        event.elapsed_ms = clock - s->lifecycle.started;
        event.has_deadline = s->lifecycle.deadline != 0;
        event.remaining_ms = s->lifecycle.deadline > clock ? s->lifecycle.deadline - clock : 0;
        event.has_wake = s->lifecycle.wake != 0;
        event.wake_remaining_ms = s->lifecycle.wake > clock ? s->lifecycle.wake - clock : 0;
        event.truncated = s->truncated;
        event.status = s->finished ? (s->error.empty() ? (s->reason.empty() ? "exited" : s->reason) : "failed")
                                   : (s->reason.empty() ? "running" : "terminating");
        event.error = s->error;
        event.output = s->id;
        if (s->files) {
            event.stdout_path = s->files->stdout_path; event.stderr_path = s->files->stderr_path;
            event.stdout_total = OutputFiles::size(s->files->out);
            event.stderr_total = OutputFiles::size(s->files->err);
            if (s->inline_limit < 0 || event.stdout_total + event.stderr_total <= static_cast<unsigned>(s->inline_limit)) {
                event.stdout_bytes = OutputFiles::read(s->files->out, event.stdout_total);
                event.stderr_bytes = OutputFiles::read(s->files->err, event.stderr_total);
                event.inline_output = true;
            }
        }
        event.has_returncode = s->finished && s->pid > 0;
#ifdef PAL_FORK_IMAGE
        if (s->delegated && !s->confirmed) event.has_returncode = false;
#endif
        event.returncode = s->returncode; event.signal = s->signal;
        return event;
    }
    static void close_poll(Poll*& poll) {
        if (!poll) return;
#ifdef _WIN32
        uv_timer_stop(&poll->handle);
#else
        uv_poll_stop(&poll->handle);
#endif
        uv_close(reinterpret_cast<uv_handle_t*>(&poll->handle), [](uv_handle_t* handle) {
            auto* p = static_cast<Poll*>(handle->data); ::close(p->fd); delete p;
        });
        poll = nullptr;
    }
    static void close_timer(Timer* timer) {
        auto& timers = timer->session->timers;
        timers.erase(std::remove(timers.begin(), timers.end(), timer), timers.end());
        uv_timer_stop(&timer->handle);
        uv_close(reinterpret_cast<uv_handle_t*>(&timer->handle), [](uv_handle_t* handle) {
            delete static_cast<Timer*>(handle->data);
        });
    }
    void timer(const std::shared_ptr<Session>& s, TimerKind kind, id_t ms,
               id_t request = 0, bool initial = false) {
        auto* value = new Timer{{}, s, kind, request, initial, s->lifecycle.generation};
        int code = uv_timer_init(&loop, &value->handle);
        if (code) { delete value; throw std::runtime_error(uv_strerror(code)); }
        value->handle.data = value;
        s->timers.push_back(value);
        uv_update_time(&loop);
        code = uv_timer_start(&value->handle, [](uv_timer_t* handle) {
            auto* t = static_cast<Timer*>(handle->data);
            auto session = t->session;
            auto* owner = session->owner;
            const auto kind = t->kind;
            if (kind == TimerKind::wait) {
                if (t->initial) session->exposed = true;
                owner->emit(owner->snapshot(session, t->request, t->initial));
            }
            if (kind == TimerKind::watch && !session->exit_seen
                && session->lifecycle.fire(owner->now(), t->generation)) {
                ++session->event_sequence;
                auto event = owner->snapshot(session, 0);
                event.event_kind = "wait_expired";
                owner->emit(std::move(event));
            }
            close_timer(t);
            if (kind == TimerKind::deadline && !session->settled) {
                if (session->reason.empty()) session->reason = "timed_out";
                session->controller->cancel(true);
            } else if (kind == TimerKind::kill && !session->settled) {
                signal_job(session, SIGKILL);
#ifdef PAL_FORK_IMAGE
                if (session->receipt_poll) {
                    try { owner->timer(session, TimerKind::receipt, 1000); }
                    catch (...) { owner->finish_receipt(session, false); }
                }
            } else if (kind == TimerKind::receipt && session->receipt_poll) {
                owner->finish_receipt(session, false);
#endif
            }
        }, ms, 0);
        if (code) { close_timer(value); throw std::runtime_error(uv_strerror(code)); }
    }
#ifdef _WIN32
    void arm(Poll* p) {
        const int code = uv_timer_start(&p->handle, [](uv_timer_t* h) {
            auto* p = static_cast<Poll*>(h->data);
            auto s = p->session;
            bool eof = false;
            char bytes[8192];
            for (int i = 0; i < 32; ++i) {
                int count = read_child_pipe(p->fd, bytes, sizeof(bytes));
                if (count == -2) break;
                if (count <= 0) {
                    if (count < 0) { s->error = "Windows output pipe failed"; s->controller->cancel(true); }
                    eof = true; break;
                }
                try {
                    if (s->error.empty()) {
                        auto amount = s->output_limit ? std::min<id_t>(count, s->output_limit-s->captured) : id_t(count);
                        s->files->append(bytes, amount, p->error);
                        s->captured += amount;
                        if (amount != id_t(count)) {
                            s->truncated = true;
                            s->error = "output_limit_exceeded: retained output is incomplete";
                            s->controller->cancel(true);
                        }
                    }
                } catch (const std::exception& e) { s->error = e.what(); s->controller->cancel(true); }
            }
            if (eof) {
                if (p->error) close_poll(s->errors); else close_poll(s->output);
                s->owner->settle(s);
            }
        }, 0, 10);
        if (code) throw std::runtime_error(uv_strerror(code));
    }
    Poll* poll(const std::shared_ptr<Session>& s, int fd, bool error) {
        auto* value = new Poll{{}, s, fd, error};
        int code = uv_timer_init(&loop, &value->handle);
        if (code) { delete value; ::close(fd); throw std::runtime_error(uv_strerror(code)); }
        value->handle.data = value;
        try { arm(value); } catch (...) { close_poll(value); throw; }
        return value;
    }
#else
    void arm(Poll* p) {
        int events = UV_READABLE;
        if (!p->error && p->session->tty && !p->session->input.empty()) events |= UV_WRITABLE;
        int code = uv_poll_start(&p->handle, events, [](uv_poll_t* handle, int status, int events) {
            auto* poll = static_cast<Poll*>(handle->data);
            auto session = poll->session;
            auto* owner = session->owner;
            if ((events & UV_WRITABLE) && !session->input.empty()) {
                ssize_t count = ::write(poll->fd, session->input.data(), session->input.size());
                if (count > 0) session->input.erase(0, static_cast<std::size_t>(count));
                else if (count < 0 && errno != EINTR && errno != EAGAIN) {
                    session->error = "PTY input failed"; session->input.clear();
                    session->controller->cancel(true);
                }
            }
            bool eof = status < 0;
            if ((events & UV_READABLE) || status < 0) {
                char bytes[8192];
                for (int round = 0; round < 32; ++round) {
                    const auto count = ::read(poll->fd, bytes, sizeof(bytes));
                    if (count > 0) {
                        try {
                            if (session->error.empty()) {
                                const auto amount = session->output_limit
                                    ? std::min<id_t>(count, session->output_limit - session->captured)
                                    : static_cast<id_t>(count);
                                session->files->append(bytes, amount, poll->error);
                                session->captured += amount;
                                if (amount != static_cast<id_t>(count)) {
                                    session->truncated = true;
                                    session->error = "output_limit_exceeded: retained output is incomplete";
                                    session->controller->cancel(true);
                                }
                            }
                        }
                        catch (const std::exception& e) {
                            session->error = e.what();
                            session->controller->cancel(true);
                        }
                    }
                    else if (count < 0 && errno == EINTR) continue;
                    else { eof = count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK); break; }
                }
            }
            if (eof) {
                if (poll->error) close_poll(session->errors); else close_poll(session->output);
                owner->settle(session);
            } else owner->arm(poll);
        });
        if (code) throw std::runtime_error(uv_strerror(code));
    }
    Poll* poll(const std::shared_ptr<Session>& s, int fd, bool error) {
        auto* value = new Poll{{}, s, fd, error};
        if (fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) {
            delete value; ::close(fd); throw std::runtime_error("nonblocking setup failed");
        }
        int code = uv_poll_init(&loop, &value->handle, fd);
        if (code) { delete value; ::close(fd); throw std::runtime_error(uv_strerror(code)); }
        value->handle.data = value;
        try { arm(value); }
        catch (...) { close_poll(value); throw; }
        return value;
    }
#endif
    void spawn(const std::shared_ptr<Session>& s) {
        Child child;
#if defined(__linux__) || defined(PAL_FORK_IMAGE)
#ifdef PAL_FORK_IMAGE
        if (bash_pool.on_demand() && s->cwd.empty() && !s->allow_privilege && !s->stdin_text) {
            std::unique_ptr<char, decltype(&std::free)> cwd(getcwd(nullptr, 0), &std::free);
            if (cwd) s->cwd = cwd.get();
        }
        if (bash_pool.on_demand() && !s->allow_privilege && !s->stdin_text &&
            bash_pool.eligible(s->shell, s->cwd, s->command)) {
            bash_pool.submit(&loop, s->cwd, output_dir, s->command, s->tty, s->output_limit != 0,
                [this, s] { return stopping || !s->reason.empty(); },
                [this, s](Child job, std::unique_ptr<OutputFiles> files, std::string error) {
                    if (job.pid > 0) {
                        s->files = std::move(files);
                        try { adopt(s, job); return; }
                        catch (const std::exception& e) { error = e.what(); }
                    }
                    s->error = std::move(error);
                    if (s->error.empty()) s->reason = "cancelled";
                    finish_process(s);
                });
            return;
        }
#endif
        const bool warm = !s->tty && !s->allow_privilege && !s->stdin_text && !s->output_limit
                       && bash_pool.eligible(s->shell, s->cwd, s->command);
        if (warm) child = bash_pool.take(s->shell, s->cwd, s->command, s->files);
#endif
#ifdef _WIN32
        s->files = std::make_unique<OutputFiles>();
#else
        if (!s->files) s->files = std::make_unique<OutputFiles>(output_dir);
#endif
        std::unique_ptr<InputFile> input;
        if (s->stdin_text) {
            input = std::make_unique<InputFile>(*s->stdin_text);
            s->stdin_text.reset();
        }
        if (child.pid < 0) child = spawn_child(s->shell, s->command, s->cwd, s->tty, s->files->out, s->files->err,
                                  s->output_limit != 0, s->allow_privilege, input ? input->fd() : -1);
        adopt(s, child);
#if defined(__linux__) || defined(PAL_FORK_IMAGE)
        if (warm) bash_pool.replenish(&loop, s->cwd, output_dir);
#endif
    }
    static void signal_job(const std::shared_ptr<Session>& s, int signo) noexcept {
#ifdef PAL_FORK_IMAGE
        if (s->delegated) {
            if (s->custody < 0 || s->exit_seen) return;
            if (!s->receipt.accept(signo == SIGKILL ? Job::Event::Force : Job::Event::Cancel)) return;
#ifdef __linux__
            if (signo == SIGKILL) {
                // Target the bound session group even when its wait parent is stopped.
                constexpr unsigned process_group = 1U << 2; // PIDFD_SIGNAL_PROCESS_GROUP
                if (syscall(SYS_pidfd_send_signal, s->job_fd, SIGKILL, nullptr, process_group) < 0 && errno != ESRCH)
                    std::perror("Bash job group kill");
                if (syscall(SYS_pidfd_send_signal, s->parent_fd, SIGCONT, nullptr, 0) < 0 && errno != ESRCH)
                    std::perror("Bash reaper resume");
            }
#endif
            unsigned char byte = static_cast<unsigned char>(signo);
            ssize_t sent;
            do sent = send(s->custody, &byte, 1, MSG_NOSIGNAL | MSG_DONTWAIT);
            while (sent < 0 && errno == EINTR);
            if (sent != 1) ::shutdown(s->custody, SHUT_WR);
            return;
        }
#endif
        signal_child(s->pid, s->tty && s->output ? s->output->fd : -1, signo);
    }
#ifdef PAL_FORK_IMAGE
    struct Receipt {
        uv_poll_t poll{};
        Impl* owner;
        id_t id;
        static void close(uv_poll_t* p) {
            uv_poll_stop(p);
            uv_close(reinterpret_cast<uv_handle_t*>(p), [](uv_handle_t* handle) {
                delete static_cast<Receipt*>(handle->data);
            });
        }
    };
    void finish_receipt(const std::shared_ptr<Session>& s, bool confirmed) {
        if (!confirmed) signal_job(s, SIGKILL);
        if (!s->receipt.accept(confirmed ? Job::Event::Reap : Job::Event::Lose)) return;
        s->confirmed = confirmed;
        if (!confirmed) {
            s->error = "Bash template lost: exit status unconfirmed";
            close_poll(s->output);
            close_poll(s->errors);
        }
        s->exit_seen = true;
        Receipt::close(std::exchange(s->receipt_poll, nullptr));
        s->release_job();
        settle(s);
    }
    void watch_receipt(const std::shared_ptr<Session>& s) {
        // Live sessions cannot be evicted before settle. Only this small
        // libuv registration needs to survive until the close callback.
        std::unique_ptr<Receipt> receipt(new Receipt{{}, this, s->id});
        auto* handle = &receipt->poll;
        int code = uv_poll_init(&loop, handle, s->custody);
        if (code) throw std::runtime_error(uv_strerror(code));
        handle->data = receipt.release();
        code = uv_poll_start(handle, UV_READABLE, [](uv_poll_t* p, int status, int) {
            auto* watcher = static_cast<Receipt*>(p->data);
            auto session = watcher->owner->sessions.at(watcher->id);
            ssize_t n = -1;
            if (status >= 0) {
#ifdef __APPLE__
                auto* bytes = reinterpret_cast<char*>(&session->child_status);
                n = recv(session->custody, bytes + session->receipt_bytes,
                         sizeof(int) - session->receipt_bytes, MSG_DONTWAIT);
                if (n > 0) {
                    session->receipt_bytes += n;
                    if (session->receipt_bytes < sizeof(int)) return;
                    n = sizeof(int);
                }
#else
                n = recv(session->custody, &session->child_status, sizeof(int), MSG_DONTWAIT | MSG_TRUNC);
#endif
                if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
            }
            watcher->owner->finish_receipt(session, n == sizeof(int) &&
                (WIFEXITED(session->child_status) || WIFSIGNALED(session->child_status)));
        });
        if (code) {
            Receipt::close(handle);
            throw std::runtime_error(uv_strerror(code));
        }
        s->receipt_poll = handle;
    }
#endif
    void adopt(const std::shared_ptr<Session>& s, Child child) {
        s->pid = child.pid;
#ifdef PAL_FORK_IMAGE
        s->custody = child.custody;
        s->job_fd = child.job_fd;
        s->parent_fd = child.parent_fd;
        s->delegated = child.custody >= 0;
#endif
        try {
            if (child.output >= 0) s->output = poll(s, std::exchange(child.output, -1), false);
            if (child.error >= 0) s->errors = poll(s, std::exchange(child.error, -1), true);
            timer(s, TimerKind::wait, s->wait_ms, s->initial_request, true);
            s->lifecycle.start(now(), s->timeout_ms);
            if (s->timeout_ms) timer(s, TimerKind::deadline, s->timeout_ms);
#ifdef PAL_FORK_IMAGE
            if (s->delegated) { watch_receipt(s); return; }
#endif
            s->waiter = std::thread([this, s] {
                const int error = observe_exit(s->pid);
                executor->dispatch(ff::task_wrapper_sbo([this, s, error]() noexcept {
                    s->waiter.join();
                    if (error) s->error = "waitid failed: " + std::to_string(error);
                    s->exit_seen = true;
                    // Retain the unreaped leader while retiring any surviving group members.
                    signal_job(s, SIGKILL);
                    settle(s);
                }));
            });
        } catch (...) {
            signal_job(s, SIGKILL);
#ifdef PAL_FORK_IMAGE
            if (s->delegated) {
                s->release_job();
            } else
#endif
            reap_child(s->pid);
            if (child.output >= 0) ::close(child.output);
            if (child.error >= 0) ::close(child.error);
            close_poll(s->output); close_poll(s->errors);
            for (auto* t : std::vector<Timer*>(s->timers)) close_timer(t);
            throw;
        }
    }
    void request_stop(const std::shared_ptr<Session>& s) noexcept {
        if (s->settled) return;
        s->lifecycle.stop();
        cancel_timer(s, TimerKind::watch);
        if (s->reason.empty()) s->reason = "cancelled";
#ifdef PAL_FORK_IMAGE
        if (s->pid < 0) return; // pending admission observes cancellation before sending
#endif
        signal_job(s, SIGTERM);
        try { timer(s, TimerKind::kill, 1000); }
        catch (...) { signal_job(s, SIGKILL); }
    }
    void settle(const std::shared_ptr<Session>& s) {
        if (s->settled || !s->exit_seen || s->output || s->errors) return;
        try {
#ifdef PAL_FORK_IMAGE
            if (s->delegated && !s->confirmed) { finish_process(s); return; }
            const auto status = s->delegated ? s->child_status : reap_child(s->pid);
#else
            const auto status = reap_child(s->pid);
#endif
#ifdef _WIN32
            s->signal = 0; s->returncode = status;
#else
            s->signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
            s->returncode = s->signal ? -s->signal : WEXITSTATUS(status);
#endif
        } catch (const std::exception& e) { s->error = e.what(); }
        finish_process(s);
    }
    void finish_process(const std::shared_ptr<Session>& s) {
        s->settled = true;
        auto* awaitable = std::exchange(s->awaitable, nullptr);
        if (awaitable) {
            awaitable->resume(Result(ff::value_tag, s->returncode));
            awaitable->release();
        }
        complete(s);
    }
    void complete(const std::shared_ptr<Session>& s) noexcept {
        if (!s->settled || !s->flow_done || s->finished) return;
        s->finished = true;
        s->finished_at = now();
        s->lifecycle.stop();
        ++s->event_sequence;
        if (!s->lifecycle.watching) s->result_delivered = true;
        bool initial_delivered = s->exposed;
        for (auto* t : std::vector<Timer*>(s->timers)) {
            if (t->kind == TimerKind::wait) {
                emit(snapshot(s, t->request, t->initial));
                if (t->initial) initial_delivered = true;
            }
            close_timer(t);
        }
        if (!initial_delivered) emit(snapshot(s, s->initial_request, true));
        if (s->exposed) {
            auto event = snapshot(s, 0);
            event.event_kind = "terminal";
            emit(std::move(event));
        }
        completed.push_back(s->id);
        maybe_shutdown();
    }
    void begin(const std::shared_ptr<Session>& s) {
        // Every live process reserves a result slot before spawning. Otherwise
        // concurrent completions could overrun the retained-result capacity.
        while (sessions.size() >= completed_capacity) {
            auto item = std::find_if(completed.begin(), completed.end(), [this](id_t id) {
                return sessions.at(id)->result_delivered;
            });
            if (item == completed.end()) throw std::runtime_error("result_capacity: wait for running sessions or acknowledge/release completed results");
            sessions.erase(*item); completed.erase(item);
        }
        ff::flow_runner<Blueprint, Receiver> runner(blueprint, s->controller, Receiver{s});
        sessions.emplace(s->id, s);
        runner(s);
    }
    void maybe_shutdown() {
        if (!stopping) return;
        for (const auto& item : sessions) if (!item.second->finished) return;
        sessions.clear(); completed.clear();
        executor->close();
    }
    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(ingress);
            if (closed) return;
            closed = true;
            executor->dispatch(ff::task_wrapper_sbo([this]() noexcept {
                stopping = true;
                auto current = sessions;
                for (const auto& item : current) if (!item.second->finished) item.second->controller->cancel(true);
                maybe_shutdown();
            }));
        }
        reactor.join();
        notifier = {};
    }
};

thread_local Engine::Impl* Engine::Impl::delivering = nullptr;

unsigned Engine::bash_mode(bool local) {
#if defined(__linux__) || defined(PAL_FORK_IMAGE)
    const char* setting = std::getenv("PAL_SHELL_BASH_POOL");
    if (setting && *setting && setting[0] >= '0' && setting[0] <= '4' && !setting[1]) {
        if (*setting == '0' || !local) return 0;
#ifndef PAL_FORK_IMAGE
        return unsigned(*setting - '0');
#endif
    } else if (setting && *setting && std::string_view(setting) != "demand") {
        throw std::invalid_argument("PAL_SHELL_BASH_POOL must be 0..4 or demand");
    }
#ifdef PAL_FORK_IMAGE
#ifdef __APPLE__
    if (setting && std::string_view(setting) == "demand" && BashPool::compatible()) return BashPool::demand;
#else
    int probe = syscall(SYS_pidfd_open, getpid(), 0);
    if (probe >= 0) {
        const auto rc = syscall(SYS_pidfd_send_signal, probe, 0, nullptr, 1U << 2);
        const bool supported = rc == 0 || errno == ESRCH;
        ::close(probe);
        if (supported && access("/proc/self/fd", X_OK) == 0 && BashPool::compatible())
            return setting && *setting && *setting != 'd' ? unsigned(*setting - '0') : BashPool::demand;
    }
#endif
#endif
    if (setting && *setting) throw std::runtime_error("Bash fork backend unavailable");
#else
    (void)local;
#endif
    return 0;
}

Engine::Engine(unsigned capacity, id_t first, id_t end, std::string directory, unsigned warm_bash)
    : impl_(std::make_unique<Impl>(capacity, first, end, std::move(directory), warm_bash)) {}
Engine::~Engine() = default;
void Engine::bind(std::function<void(const Event&)> notifier) {
    std::lock_guard<std::mutex> lock(impl_->ingress);
    if (impl_->closed || impl_->notifier) throw std::runtime_error("callback already bound or runtime closed");
    impl_->notifier = std::move(notifier);
}
void Engine::run(id_t request, std::string shell, std::string command, std::string cwd,
                  bool tty, int wait_ms, int timeout_ms, int inline_limit) {
    run_limited(request, std::move(shell), std::move(command), std::move(cwd), tty,
                wait_ms, timeout_ms, inline_limit, 0);
}
void Engine::run_limited(id_t request, std::string shell, std::string command, std::string cwd,
                         bool tty, int wait_ms, int timeout_ms, int inline_limit, id_t output_limit) {
    launch(request, std::move(shell), std::move(command), std::move(cwd), tty,
           wait_ms, timeout_ms, inline_limit, output_limit, false);
}
void Engine::run_authorized(id_t request, std::string shell, std::string command, std::string cwd,
                             bool tty, int wait_ms, int timeout_ms, int inline_limit) {
    run_limited_authorized(request, std::move(shell), std::move(command), std::move(cwd), tty,
                           wait_ms, timeout_ms, inline_limit, 0);
}
void Engine::run_limited_authorized(id_t request, std::string shell, std::string command, std::string cwd,
                                     bool tty, int wait_ms, int timeout_ms, int inline_limit, id_t output_limit) {
    if (tty) throw std::invalid_argument("privilege_pty_unsupported: approved commands cannot open a PTY");
    launch(request, std::move(shell), std::move(command), std::move(cwd), tty,
           wait_ms, timeout_ms, inline_limit, output_limit, true);
}
void Engine::run_with_stdin(id_t request, std::string shell, std::string command, std::string cwd,
    bool tty, int wait_ms, int timeout_ms, int inline_limit, std::string stdin_text) {
    launch(request, std::move(shell), std::move(command), std::move(cwd), tty,
           wait_ms, timeout_ms, inline_limit, 0, false, std::move(stdin_text));
}
void Engine::run_limited_with_stdin(id_t request, std::string shell, std::string command, std::string cwd,
    bool tty, int wait_ms, int timeout_ms, int inline_limit, id_t output_limit, std::string stdin_text) {
    launch(request, std::move(shell), std::move(command), std::move(cwd), tty,
           wait_ms, timeout_ms, inline_limit, output_limit, false, std::move(stdin_text));
}
void Engine::run_authorized_with_stdin(id_t request, std::string shell, std::string command, std::string cwd,
    bool tty, int wait_ms, int timeout_ms, int inline_limit, std::string stdin_text) {
    launch(request, std::move(shell), std::move(command), std::move(cwd), tty,
           wait_ms, timeout_ms, inline_limit, 0, true, std::move(stdin_text));
}
void Engine::run_limited_authorized_with_stdin(id_t request, std::string shell, std::string command, std::string cwd,
    bool tty, int wait_ms, int timeout_ms, int inline_limit, id_t output_limit, std::string stdin_text) {
    launch(request, std::move(shell), std::move(command), std::move(cwd), tty,
           wait_ms, timeout_ms, inline_limit, output_limit, true, std::move(stdin_text));
}
void Engine::launch(id_t request, std::string shell, std::string command, std::string cwd,
                     bool tty, int wait_ms, int timeout_ms, int inline_limit,
                     id_t output_limit, bool allow_privilege, std::optional<std::string> stdin_text) {
    if (tty && stdin_text) throw std::invalid_argument("stdin_pty_conflict: stdin requires tty=false");
    if (inline_limit < -1) throw std::invalid_argument("invalid output budget");
    if (wait_ms < 0 || timeout_ms < 0) throw std::invalid_argument("negative timeout");
    for (const auto* value : {&shell, &command, &cwd})
        if (value->find('\0') != std::string::npos) throw std::invalid_argument("NUL in command/path");
#ifdef _WIN32
    if (shell.empty() || !std::filesystem::u8path(shell).is_absolute() || command.empty()) throw std::invalid_argument("absolute shell path and command required");
#else
    if (shell.empty() || shell.front() != '/' || command.empty()) throw std::invalid_argument("absolute shell path and command required");
#endif
    auto session = std::make_shared<Impl::Session>(impl_.get(), request);
    session->shell = std::move(shell); session->command = std::move(command); session->cwd = std::move(cwd);
    session->inline_limit = inline_limit;
    session->output_limit = output_limit;
    session->allow_privilege = allow_privilege;
    session->stdin_text = std::move(stdin_text);
    session->tty = tty; session->wait_ms = wait_ms; session->timeout_ms = timeout_ms;
    impl_->post(request, [owner = impl_.get(), session] { owner->begin(session); });
}
void Engine::read(id_t request, id_t id, int wait_ms) {
    if (wait_ms < 0) throw std::invalid_argument("negative wait budget");
    impl_->post(request, [=] {
        auto session = impl_->lookup(id);
        if (session->finished) impl_->emit(impl_->snapshot(session, request));
        else impl_->timer(session, Impl::TimerKind::wait, wait_ms, request);
    });
}
void Engine::watch(id_t request, id_t id, int wait_ms, int extend_by_ms) {
    if (wait_ms <= 0 || wait_ms > 300000 || extend_by_ms < 0) throw std::invalid_argument("invalid watch budget");
    impl_->post(request, [=] {
        auto s = impl_->lookup(id);
        if (s->exit_seen) throw std::runtime_error("session_not_running: process has exited");
        s->lifecycle.watch(impl_->now(), wait_ms, extend_by_ms);
        impl_->cancel_timer(s, Impl::TimerKind::watch);
        if (extend_by_ms) impl_->reset_deadline(s);
        impl_->timer(s, Impl::TimerKind::watch, wait_ms);
        impl_->emit(impl_->snapshot(s, request));
    });
}
void Engine::extend(id_t request, id_t id, int extend_by_ms) {
    if (extend_by_ms <= 0) throw std::invalid_argument("positive extension required");
    impl_->post(request, [=] {
        auto s = impl_->lookup(id);
        if (s->exit_seen) throw std::runtime_error("session_not_running: process has exited");
        s->lifecycle.extend(impl_->now(), extend_by_ms);
        impl_->reset_deadline(s);
        impl_->emit(impl_->snapshot(s, request));
    });
}
void Engine::unwatch(id_t request, id_t id) {
    impl_->post(request, [=] {
        auto s = impl_->lookup(id);
        s->lifecycle.unwatch();
        impl_->cancel_timer(s, Impl::TimerKind::watch);
        if (s->finished) s->result_delivered = true;
        impl_->emit(impl_->snapshot(s, request));
    });
}
void Engine::write(id_t request, id_t id, std::string input) {
    impl_->post(request, [this, request, id, input = std::move(input)] {
        auto session = impl_->lookup(id);
        if (!session->tty || !session->output || session->exit_seen || !session->reason.empty())
            throw std::runtime_error("stdin_closed: no writable PTY");
        if (session->input.size() + input.size() > 65536) throw std::runtime_error("input buffer full");
        session->input += input;
        impl_->arm(session->output);
        auto event = impl_->snapshot(session, request); event.status = "input_accepted";
        impl_->emit(std::move(event));
    });
}
void Engine::resize(id_t request, id_t id, int rows, int columns) {
    if (rows < 1 || columns < 1 || rows > 65535 || columns > 65535) throw std::invalid_argument("invalid terminal size");
    impl_->post(request, [=] {
        auto session = impl_->lookup(id);
        if (!session->tty || !session->output || session->exit_seen) throw std::runtime_error("no live PTY");
#ifdef _WIN32
        throw std::runtime_error("pty_unsupported: Windows prototype has no ConPTY");
#else
        winsize size{}; size.ws_row = rows; size.ws_col = columns;
        if (ioctl(session->output->fd, TIOCSWINSZ, &size)) throw std::runtime_error("resize failed");
#endif
        impl_->emit(impl_->snapshot(session, request));
    });
}
void Engine::terminate(id_t request, id_t id) {
    impl_->post(request, [=] {
        auto session = impl_->lookup(id);
        if (!session->finished) session->controller->cancel(true);
        impl_->emit(impl_->snapshot(session, request));
    });
}
void Engine::release(id_t request, id_t id) {
    impl_->post(request, [=] {
        auto session = impl_->lookup(id);
        if (!session->finished) throw std::runtime_error("session still running; terminate first");
        // A closing uv handle may retain the session until a later loop turn.
        // Release the output owner before publishing the release receipt.
        session->files.reset();
        impl_->sessions.erase(id);
        auto& done = impl_->completed;
        done.erase(std::remove(done.begin(), done.end(), id), done.end());
        Event event; event.request = request; event.session = id; event.status = "released"; impl_->emit(std::move(event));
    });
}
void Engine::release_output(id_t request, id_t id) {
    impl_->post(request, [=] {
        auto found = impl_->sessions.find(id);
        // Handoff acknowledgement can be retried after the first reply is lost.
        if (found != impl_->sessions.end()) {
            if (!found->second->finished) throw std::runtime_error("output is still being written");
            found->second->files.reset();
            impl_->sessions.erase(found);
        }
        auto& done = impl_->completed;
        done.erase(std::remove(done.begin(), done.end(), id), done.end());
        Event event; event.request = request; event.status = "output_released";
        impl_->emit(std::move(event));
    });
}
void Engine::acknowledge(id_t request, id_t id, bool terminal) {
    impl_->post(request, [=] {
        auto session = impl_->lookup(id);
        session->delivered = true;
        if (terminal && session->finished) session->result_delivered = true;
        Event event; event.request = request; event.session = id; event.status = "acknowledged";
        impl_->emit(std::move(event));
    });
}
void Engine::cancel_request(id_t request, id_t target) {
    impl_->post(request, [=] {
        auto current = impl_->sessions;
        for (const auto& item : current) {
            auto session = item.second;
            if (session->initial_request == target && !session->delivered && !session->finished)
                session->controller->cancel(true);
            for (auto* timer : std::vector<Impl::Timer*>(session->timers)) {
                if (timer->kind == Impl::TimerKind::wait && timer->request == target && !timer->initial) {
                    auto event = impl_->snapshot(session, target); event.status = "wait_cancelled";
                    impl_->emit(std::move(event)); Impl::close_timer(timer);
                }
            }
        }
        Event event; event.request = request; event.status = "cancel_requested";
        impl_->emit(std::move(event));
    });
}
void Engine::acquire_write(id_t request) {
    impl_->post(request, [=] {
        // Keep API 2 lease tokens for existing callers without excluding other
        // tool calls or shell sessions. State changes stay on the reactor.
        const id_t lease = impl_->allocate_id();
        impl_->write_leases.insert(lease);
        Event event; event.request = request; event.session = lease; event.status = "write_acquired";
        impl_->emit(std::move(event));
    });
}
void Engine::release_write(id_t request, id_t lease) {
    impl_->post(request, [=] {
        if (!impl_->write_leases.erase(lease)) throw std::runtime_error("invalid write lease");
        Event event; event.request = request; event.status = "write_released"; impl_->emit(std::move(event));
    });
}
void Engine::close() {
    if (Impl::delivering == impl_.get())
        throw std::runtime_error("close must be scheduled on the host thread, outside the native callback");
    impl_->shutdown();
}
int Engine::callback_errors() const { return impl_->notification_errors.load(); }
}
