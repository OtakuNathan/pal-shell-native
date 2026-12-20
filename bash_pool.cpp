#include "bash_pool.h"

#if defined(__linux__) || defined(PAL_FORK_IMAGE)
#include <cerrno>
#include <cstdio>
#include <csignal>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/wait.h>
#include <utility>
#ifdef PAL_FORK_IMAGE
#include <lease.hpp>
#include <cstring>
#include <algorithm>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#include <libproc.h>
#include <util.h>
#include <sys/mman.h>
#include "bash_pair.inc"
#else
#include <pty.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include "bash_image.inc"
#endif
#endif

namespace portal::pal_shell {
namespace bash_pool_detail {
struct Socket {
    int fd = -1;
    ~Socket() { if (fd >= 0) ::close(fd); }
    Socket() = default;
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
};

bool same_directory(const std::string& path, pid_t pid) {
    struct stat expected{}, actual{};
#ifdef __APPLE__
    struct proc_vnodepathinfo paths{};
    if (proc_pidinfo(pid, PROC_PIDVNODEPATHINFO, 0, &paths, sizeof paths) != sizeof paths) return false;
    const auto& current = paths.pvi_cdir.vip_vi.vi_stat;
    actual.st_dev = current.vst_dev;
    actual.st_ino = current.vst_ino;
#else
    const auto proc = "/proc/" + std::to_string(pid) + "/cwd";
    if (::stat(proc.c_str(), &actual)) return false;
#endif
    return ::stat(path.c_str(), &expected) == 0
        && expected.st_dev == actual.st_dev && expected.st_ino == actual.st_ino
        && ::access(path.c_str(), X_OK) == 0;
}
}

using bash_pool_detail::Socket;
using bash_pool_detail::same_directory;

static std::string slot_script(int descriptor) {
    const auto fd = std::to_string(descriptor);
    // No job text is interpolated into this wrapper. Read one NUL-terminated
    // command after the profile has finished, then close the private socket.
    return
        "builtin printf R >&" + fd + " || exit 125; "
        "IFS= builtin read -r -d '' -u " + fd + " __pal_job || exit 125; "
        "exec " + fd + "<&-; "
        "builtin eval -- \"builtin unset __pal_job; ${__pal_job}\"";
}

#ifdef PAL_FORK_IMAGE
#ifdef __APPLE__
#include "bash_fork/darwin_platform.inc"
#else
// Bash internal globals are not a stable ABI. A different distro build
// must keep using the regular launcher until the worker is rebuilt.
bool BashPool::compatible() {
    Socket binary;
    binary.fd = open("/bin/bash", O_RDONLY | O_CLOEXEC);
    unsigned char header[4096];
    if (binary.fd < 0 || read(binary.fd, header, sizeof header) != sizeof header) return false;
    return std::search(std::begin(header), std::end(header), std::begin(bash_build_id),
                       std::end(bash_build_id)) != std::end(header);
}
#endif
#include "bash_fork/template.inc"
#endif

struct BashPool::Slot {
    std::string cwd;
    Socket control;
#ifdef PAL_FORK_IMAGE
    Socket master, errors, custody, job_fd, parent_fd;
#endif
    std::unique_ptr<OutputFiles> files;
    pid_t pid = -1;

    Slot([[maybe_unused]] BashPool& pool, std::string path, const std::string& directory, [[maybe_unused]] bool tty = false, [[maybe_unused]] bool limited = false)
        : cwd(std::move(path)), files(std::make_unique<OutputFiles>(directory)) {
        Socket peer;
        int pair[2];
#ifdef __APPLE__
        if (make_pair(pair))
#else
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair))
#endif
            throw std::system_error(errno, std::generic_category(), "Bash pool socket");
        control.fd = pair[0];
        peer.fd = pair[1];
        if (peer.fd < 3) throw std::runtime_error("Bash startup descriptor overlaps stdio");
#ifdef PAL_FORK_IMAGE
        Socket slave, out, err;
        if (tty) {
            winsize size{};
            size.ws_row = 24;
            size.ws_col = 80;
            if (openpty(&master.fd, &slave.fd, nullptr, nullptr, &size) < 0 ||
                fcntl(master.fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(slave.fd, F_SETFD, FD_CLOEXEC) < 0)
                throw std::system_error(errno, std::generic_category(), "job PTY");
        } else if (limited) {
#ifdef __APPLE__
            if (make_pair(pair, true))
#else
            if (pipe2(pair, O_CLOEXEC))
#endif
                throw std::system_error(errno, std::generic_category(), "job stdout");
            master.fd = pair[0];
            out.fd = pair[1];
#ifdef __APPLE__
            if (make_pair(pair, true))
#else
            if (pipe2(pair, O_CLOEXEC))
#endif
                throw std::system_error(errno, std::generic_category(), "job stderr");
            errors.fd = pair[0];
            err.fd = pair[1];
        }
        auto& source = pool.source_;
        if (source && (source->cwd != cwd || !same_directory(cwd, source->pid))) pool.drain_source();
        if (!source)
            source = std::make_unique<Template>(cwd, directory
#ifdef __APPLE__
                                                 , pool.root_
#endif
            );
        try {
            pid = source->prepare(lease::access::make_ro(*files), peer, control.fd, slave.fd, tty ? master.fd : -1,
                                  out.fd, err.fd, custody, job_fd, parent_fd);
        } catch (...) {
            // A suspended template can time out before it has even forked.
            // Let it observe the closed channels and retire the abandoned slot.
#ifdef __APPLE__
            // This is our unreaped direct child, exclusively held during preparation.
            if (!source->exited() && kill(source->pid, SIGCONT) < 0 && errno != ESRCH)
#else
            if (parent_fd.fd >= 0 && syscall(SYS_pidfd_send_signal, parent_fd.fd, SIGCONT, nullptr, 0) < 0 && errno != ESRCH)
#endif
                std::perror("Bash admission cleanup");
            pool.drain_source();
            throw;
        }
#else
        const auto script = slot_script(peer.fd);
        pid = spawn_child("/bin/bash", script, cwd, false, files->out, files->err,
                          false, false, -1, peer.fd).pid;
#endif
    }
    ~Slot() {
#ifndef PAL_FORK_IMAGE
        if (pid <= 0) return;
        signal_child(pid, -1, SIGKILL);
        while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
#endif
    }
};

// Preparation never holds up the session lane. uv_run drains outstanding
// requests before Engine destruction, including when the client disconnects.
struct BashPool::Fill {
    uv_work_t work{};
    BashPool& pool;
    std::string cwd, directory;
    std::unique_ptr<Slot> slot;
    static void prepare(uv_work_t* request) noexcept {
        auto& job = *static_cast<Fill*>(request->data);
        job.slot.reset();
        try {
            job.slot = std::make_unique<Slot>(job.pool, std::move(job.cwd), job.directory);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "Bash prewarm failed: %s\n", error.what());
        }
    }
    static void publish(uv_work_t* request, int status) noexcept {
        std::unique_ptr<Fill> job(static_cast<Fill*>(request->data));
        auto& pool = job->pool;
        --pool.pending_;
#ifdef PAL_FORK_IMAGE
        pool.publish_draining(request->loop);
#endif
        if (status || !job->slot) return;
        for (auto& slot : pool.slots_) {
            if (!slot) { slot = std::move(job->slot); return; }
        }
    }
};

#ifdef PAL_FORK_IMAGE
#include "bash_fork/demand.inc"
#endif

BashPool::BashPool(unsigned capacity) : capacity_(capacity) {
#ifdef PAL_FORK_IMAGE
#ifdef __APPLE__
    if (on_demand()) root_ = pair_root();
#endif
    if (on_demand()) return;
#endif
    if (capacity > slots_.size()) throw std::invalid_argument("invalid Bash pool size");
}
BashPool::~BashPool() = default;

bool BashPool::eligible(const std::string& shell, const std::string& cwd, const std::string& command) const {
#ifdef __APPLE__
    if (!capacity_ || shell != root_ + "/bash") return false;
#else
    if (!capacity_ || shell != "/bin/bash") return false;
#endif
    return !cwd.empty() && cwd.front() == '/'
        && command.size() < 4096;
}

Child BashPool::take(const std::string& shell, const std::string& cwd, const std::string& command,
                     std::unique_ptr<OutputFiles>& files) {
    if (!eligible(shell, cwd, command)) return {};
    for (auto& slot : slots_) {
        if (!slot || slot->cwd != cwd) continue;
        char ready = 0;
        auto n = ::recv(slot->control.fd, &ready, 1, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        auto worker = std::move(slot);
        if (n != 1 || ready != 'R' || !same_directory(cwd, worker->pid)) continue;
        // Only the last byte commits a job. Short sends cannot execute a
        // prefix. Once committed there is no retry, even if Bash dies.
        const auto size = command.size() + 1;
        if (::send(worker->control.fd, command.c_str(), size, MSG_DONTWAIT | MSG_NOSIGNAL)
            != static_cast<ssize_t>(size)) continue;
        files = std::move(worker->files);
        Child child{std::exchange(worker->pid, -1), -1, -1};
#ifdef PAL_FORK_IMAGE
        child.custody = std::exchange(worker->custody.fd, -1);
        child.job_fd = std::exchange(worker->job_fd.fd, -1);
        child.parent_fd = std::exchange(worker->parent_fd.fd, -1);
#endif
        return child;
    }
    return {};
}

void BashPool::replenish(uv_loop_t* loop, const std::string& cwd, const std::string& directory) noexcept {
#ifdef PAL_FORK_IMAGE
    if (pending_) return; // A single fill owns the template until publication.
#endif
    unsigned used = pending_;
    std::unique_ptr<Slot>* stale = nullptr;
    for (auto& slot : slots_) {
        if (!slot) continue;
        ++used;
        if (slot->cwd != cwd) stale = &slot;
    }
    if (used >= capacity_ && !stale) return;
    try {
        std::unique_ptr<Fill> job(new Fill{{}, *this, cwd, directory, {}});
        if (used >= capacity_) job->slot = std::move(*stale);
        job->work.data = job.get();
        const auto code = uv_queue_work(loop, &job->work, Fill::prepare, Fill::publish);
        if (code) {
            std::fprintf(stderr, "Bash prewarm queue failed: %s\n", uv_strerror(code));
            return;
        }
        ++pending_;
        job.release();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Bash prewarm unavailable: %s\n", error.what());
    }
}
}
#endif
