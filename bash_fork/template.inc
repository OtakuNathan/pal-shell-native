// Template access is serialized by the demand queue
// in the reactor; no lease survives the synchronous SCM_RIGHTS handoff.
struct BashPool::Template {
    Socket control;
    OutputFiles startup;
    std::string cwd;
    pid_t pid = -1;

    Template(const std::string& path, const std::string& directory
#ifdef __APPLE__
             , const std::string& root
#endif
             )
        : startup(directory), cwd(path) {
        int pair[2];
#ifdef __APPLE__
        if (make_pair(pair))
#else
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair))
#endif
            throw std::system_error(errno, std::generic_category(), "template socket");
        control.fd = pair[0];
        Socket peer;
        peer.fd = pair[1];
        Socket image;
#ifdef __APPLE__
        if (!matches_image(root + "/bash", shell_digest) ||
            !matches_image(root + "/slot.bundle", bundle_digest) || root.find(char(39)) != std::string::npos)
            throw std::runtime_error("Darwin Bash pair mismatch");
        const std::string shell = root + "/bash";
        std::string script = "builtin enable -f '" + root + "/slot.bundle' pal_fork_slot || exit 125; "
#else
        const std::string shell = "/bin/bash";
        image.fd = memfd_create("pal-bash", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (image.fd < 3 || write(image.fd, bash_image, sizeof bash_image) != sizeof bash_image ||
            fcntl(image.fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL))
            throw std::system_error(errno, std::generic_category(), "seal Bash image");
        const auto fd = std::to_string(image.fd);
        std::string script = "[[ $BASH_VERSION == 5.2.* ]] || exit 125; "
            "builtin enable -f /proc/self/fd/" + fd + " pal_fork_slot || exit 125; exec " + fd + "<&-; "
#endif
            "builtin pal_fork_slot " + std::to_string(peer.fd) + " || exit 125; builtin enable -d pal_fork_slot || exit 125; " +
            slot_script(peer.fd);
        pid = spawn_child(shell, script, cwd, false, startup.out, startup.err,
                          false, false, -1, peer.fd, image.fd).pid;
    }
    bool exited() {
        if (pid < 0) return true;
        const auto result = waitpid(pid, nullptr, WNOHANG);
        if (result != pid && !(result < 0 && errno == ECHILD)) return false;
        pid = -1;
        return true;
    }
    ~Template() {
        if (control.fd >= 0) ::close(std::exchange(control.fd, -1));
        // Destruction follows slot/session teardown. Give the template time
        // to reap the final abandoned slots, even during worker shutdown.
        for (int i = 0; i < 100; ++i) {
            if (exited()) return;
            usleep(1000);
        }
        signal_child(pid, -1, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    }

    pid_t prepare(lease::access::shared_access<OutputFiles> output, Socket& sender, int receiver, int slave, int master,
                  int out, int err, Socket& custody, Socket& job_fd, Socket& parent_fd) {
        int on = 1;
        timeval timeout{2, 0};
#ifdef __APPLE__
        (void)job_fd;
        (void)parent_fd;
        if (setsockopt(receiver, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)))
#else
        parent_fd.fd = syscall(SYS_pidfd_open, pid, 0);
        // Linux UAPI SO_PASSPIDFD / SCM_PIDFD (older libc headers omit both).
        constexpr int pass_pidfd = 76, scm_pidfd = 4;
        if (parent_fd.fd < 0 || setsockopt(receiver, SOL_SOCKET, pass_pidfd, &on, sizeof(on)) ||
            setsockopt(receiver, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) ||
            setsockopt(receiver, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)))
#endif
            throw std::system_error(errno, std::generic_category(), "template admission");
        Socket supervisor;
        int pair[2];
#ifdef __APPLE__
        if (make_pair(pair))
#else
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair))
#endif
            throw std::system_error(errno, std::generic_category(), "job control");
        custody.fd = pair[0];
        supervisor.fd = pair[1];
        int fds[] = {sender.fd, slave >= 0 ? slave : out >= 0 ? out : output->out, slave >= 0 ? slave : err >= 0 ? err : output->err,
                     supervisor.fd, master >= 0 ? master : output->out};
        alignas(cmsghdr) char rights[CMSG_SPACE(sizeof(fds))]{};
        char tag = slave >= 0 ? 'T' : 'F';
        iovec vec{&tag, 1};
        msghdr request{};
        request.msg_iov = &vec;
        request.msg_iovlen = 1;
        request.msg_control = rights;
        request.msg_controllen = sizeof rights;
        auto* h = CMSG_FIRSTHDR(&request);
        h->cmsg_level = SOL_SOCKET;
        h->cmsg_type = SCM_RIGHTS;
        h->cmsg_len = CMSG_LEN(sizeof(fds));
        std::memcpy(CMSG_DATA(h), fds, sizeof(fds));
        if (sendmsg(control.fd, &request, MSG_NOSIGNAL | MSG_DONTWAIT) != 1)
            throw std::system_error(errno, std::generic_category(), "template dispatch");

        ::close(std::exchange(sender.fd, -1));
        ::close(std::exchange(supervisor.fd, -1));
#ifdef __APPLE__
        char identity[1 + sizeof(pid_t)];
        ssize_t received;
        do received = recv(receiver, identity, sizeof identity, MSG_WAITALL);
        while (received < 0 && errno == EINTR);
        if (received != sizeof identity || identity[0] != 'C')
            throw std::runtime_error("template child receipt missing");
        pid_t child;
        std::memcpy(&child, identity + 1, sizeof child);
        if (child <= 1 || child == pid || getpgid(child) != child)
            throw std::runtime_error("unexpected template child");
        return child;
#else
        alignas(cmsghdr) char credentials[CMSG_SPACE(sizeof(ucred)) + CMSG_SPACE(sizeof(int))]{};
        msghdr reply{};
        reply.msg_iov = &vec;
        reply.msg_iovlen = 1;
        reply.msg_control = credentials;
        reply.msg_controllen = sizeof credentials;
        ssize_t count;
        do count = recvmsg(receiver, &reply, MSG_CMSG_CLOEXEC); while (count < 0 && errno == EINTR);
        ucred identity{};
        if (count == 1) {
            for (h = CMSG_FIRSTHDR(&reply); h; h = CMSG_NXTHDR(&reply, h)) {
                if (h->cmsg_level != SOL_SOCKET) continue;
                if (h->cmsg_type == SCM_CREDENTIALS && h->cmsg_len == CMSG_LEN(sizeof identity))
                    std::memcpy(&identity, CMSG_DATA(h), sizeof identity);
                if (h->cmsg_type == scm_pidfd && h->cmsg_len == CMSG_LEN(sizeof(int)))
                    std::memcpy(&job_fd.fd, CMSG_DATA(h), sizeof(int));
            }
        }
        if (count != 1 || tag != 'C' || job_fd.fd < 0 || (reply.msg_flags & MSG_CTRUNC))
            throw std::runtime_error("template child receipt missing");
        if (identity.pid <= 0 || identity.pid == pid || identity.uid != getuid() ||
            getsid(identity.pid) != identity.pid)
            throw std::runtime_error("unexpected template child");
        return identity.pid;
#endif
    }
};

void BashPool::drain_source() {
    if (!source_) return;
    if (source_->exited()) source_.reset();
    else {
        // Stop accepting jobs without interrupting commands in the old cwd.
        ::close(std::exchange(source_->control.fd, -1));
        draining_.push_back(std::move(source_));
    }
}

// Only the reactor touches retired_. Transfer ownership between preparations.
// No periodic work while all templates are active or fully reaped.
void BashPool::publish_draining(uv_loop_t* loop) {
    if (draining_.empty()) return;
    for (auto& t : draining_) retired_.push_back(std::move(t));
    draining_.clear();
    if (!reap_timer_.data) {
        int code = uv_timer_init(loop, &reap_timer_);
        if (code) {
            std::fprintf(stderr, "Template monitor init failed: %s\n", uv_strerror(code));
            return;
        }
        reap_timer_.data = this;
        uv_unref(reinterpret_cast<uv_handle_t*>(&reap_timer_));
    }
    int code = uv_timer_start(&reap_timer_, [](uv_timer_t* timer) {
        auto& retired = static_cast<BashPool*>(timer->data)->retired_;
        retired.erase(std::remove_if(retired.begin(), retired.end(),
            [](const auto& t) { return t->exited(); }), retired.end());
        if (retired.empty()) uv_timer_stop(timer);
    }, 0, 50);
    if (code) std::fprintf(stderr, "Template monitor start failed: %s\n", uv_strerror(code));
}

void BashPool::close_monitor() {
    if (reap_timer_.data) uv_close(reinterpret_cast<uv_handle_t*>(&reap_timer_), nullptr);
}
