// Darwin tracks process and socket events in the same kqueue.
// Keep waitpid and all group signalling in the original wait parent.
static int single_threaded(void) {
    struct proc_taskinfo info;
    return proc_pidinfo(getpid(), PROC_PIDTASKINFO, 0, &info, sizeof info) == sizeof info
        && info.pti_threadnum == 1;
}

static int wait_jobs(struct pollfd *watches, int count) {
    struct kevent changes[1 + 2 * LIMIT], events[1 + 2 * LIMIT];
    int queue = kqueue();
    if (queue == -1) return -1;
    int n = 0;
    for (int i = 0; i < 1 + 2 * count; ++i) {
        if (watches[i].fd < 0) continue;
        const int process = i && !(i & 1);
        EV_SET(&changes[n], watches[i].fd, process ? EVFILT_PROC : EVFILT_READ,
               EV_ADD | EV_ONESHOT, process ? NOTE_EXIT : 0, 0, &watches[i]);
        ++n;
    }
    int ready = kevent(queue, changes, n, events, n, NULL);
    int error = errno;
    close(queue);
    if (ready < 0) {
        errno = error;
        return -1;
    }
    for (int i = 0; i < ready; ++i) {
        struct kevent *event = &events[i];
        struct pollfd *watch = event->udata;
        // A child may already have exited before its watch was registered.
        if (event->flags & EV_ERROR) {
            if (event->filter != EVFILT_PROC || event->data != ESRCH) {
                errno = (int)event->data;
                return -1;
            }
        }
        watch->revents = POLLIN;
    }
    return ready;
}

// A helper forked from the single-threaded template owns exactly one waitpid.
// The worker's private socket reaches it directly even if the template stops.
// Its other socket is held by the template until all admissions are drained.
static void supervise(pid_t pid, int channel, int life, int master) {
    struct shell_job job = {pid, -1, channel, master};
    for (;;) {
        struct pollfd watches[] = {{life, POLLIN, 0}, {channel, POLLIN, 0}, {pid, POLLIN, 0}};
        int n = wait_jobs(watches, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || watches[0].revents) {
            // Reap on owner loss, but do not claim normal completion.
            close(channel);
            job.channel = -1;
            break;
        }
        if (watches[2].revents) break;
        if (watches[1].revents) {
            unsigned char signo;
            ssize_t size = recv(channel, &signo, 1, MSG_DONTWAIT);
            if (size < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (size != 1 || (signo != SIGTERM && signo != SIGKILL)) break;
            stop_job(job, signo);
        }
    }
    retire(job);
    _exit(0);
}
