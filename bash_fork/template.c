// Bash 5.2 worker. Only the single-threaded template owns waitpid.
// Each job has a private control socket. No PID is accepted as authority.
#define _GNU_SOURCE 1
#include <sys/socket.h>
#include <sys/ioctl.h>
#ifdef __APPLE__
#include <sys/event.h>
#include <libproc.h>
#else
#include <sys/syscall.h>
#include <sys/prctl.h>
#endif
#include <sys/wait.h>
#include <poll.h>
#include <dirent.h>
#include <signal.h>
#include <errno.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include "config.h"
#include "builtins.h"
#include "shell.h"
#include "jobs.h"

enum { LIMIT = 64, DESCRIPTORS = 5 };
struct shell_job { pid_t pid; int pidfd, channel, master; };

static int take_slot(int control, int fds[DESCRIPTORS]) {
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int) * DESCRIPTORS)]; } ancillary;
    char tag;
    struct iovec vec = {&tag, 1};
    struct msghdr m = {.msg_iov = &vec, .msg_iovlen = 1,
                       .msg_control = ancillary.bytes, .msg_controllen = sizeof ancillary.bytes};
    ssize_t count;
#ifdef __APPLE__
    const int flags = 0; // Single-threaded. All received descriptors close before eval.
#else
    const int flags = MSG_CMSG_CLOEXEC;
#endif
    do count = recvmsg(control, &m, flags); while (count < 0 && errno == EINTR);
    if (!count) return -1;
    if (count != 1 || (tag != 'F' && tag != 'T') || (m.msg_flags & (MSG_CTRUNC | MSG_TRUNC))) _exit(125);
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    if (!h || h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS ||
        h->cmsg_len != CMSG_LEN(sizeof(int) * DESCRIPTORS)) _exit(125);
    memcpy(fds, CMSG_DATA(h), sizeof(int) * DESCRIPTORS);
    return tag == 'T';
}

static void stop_job(struct shell_job j, int signo) {
    if (j.master >= 0) {
        pid_t fg = tcgetpgrp(j.master);
        if (fg > 0 && fg != j.pid && fg != getpgrp()) kill(-fg, signo);
    }
    // Keep the leader waitable until group cleanup. The child might still
    // be between fork and setsid when admission is abandoned.
    if (kill(-j.pid, signo) < 0 && errno == ESRCH) kill(j.pid, signo);
}

static void release_job(struct shell_job j) {
    close(j.channel);
    if (j.pidfd >= 0) close(j.pidfd);
    if (j.master >= 0) close(j.master);
}

static void retire(struct shell_job j) {
    int status;
    stop_job(j, SIGKILL);
    pid_t reaped;
    do reaped = waitpid(j.pid, &status, 0); while (reaped < 0 && errno == EINTR);
    if (reaped == j.pid && j.channel >= 0) send(j.channel, &status, sizeof(status), MSG_NOSIGNAL | MSG_DONTWAIT);
    release_job(j);
}

#ifdef __APPLE__
#include "darwin.inc"
#else
// Startup hooks may have loaded extensions. Forking a multi-threaded
// interpreter and continuing to run it would inherit foreign lock state.
static int single_threaded(void) {
    DIR *tasks = opendir("/proc/self/task");
    if (!tasks) return 0;
    int count = 0;
    struct dirent *item;
    errno = 0;
    while ((item = readdir(tasks))) {
        if (item->d_name[0] != '.') ++count;
    }
    int ok = errno == 0 && count == 1;
    closedir(tasks);
    return ok;
}

#endif

static int fork_slot(WORD_LIST *args) {
    if (!args || args->next) return 125;
    const int control = atoi(args->word->word);
    if (control < 3 || job_control || !single_threaded()) return 125;
    struct sigaction previous, normal = {.sa_handler = SIG_DFL};
    sigemptyset(&normal.sa_mask);
    // Bash's ordinary SIGCHLD handler could consume a job's status first.
    if (sigaction(SIGCHLD, &normal, &previous)) return 125;
    const pid_t owner = getpid();
    struct shell_job jobs[LIMIT];
    int count = 0, accepting = 1;
    while (accepting || count) {
        struct pollfd watches[1 + 2 * LIMIT];
        watches[0] = (struct pollfd){accepting && count < LIMIT ? control : -1, POLLIN, 0};
        for (int i = 0; i < count; ++i) {
            watches[1 + 2*i] = (struct pollfd){jobs[i].channel, POLLIN, 0};
#ifdef __APPLE__
            watches[2 + 2*i] = (struct pollfd){jobs[i].pid, POLLIN, 0};
#else
            watches[2 + 2*i] = (struct pollfd){jobs[i].pidfd, POLLIN, 0};
#endif
        }
#ifdef __APPLE__
        int ready = wait_jobs(watches, count);
#else
        int ready = poll(watches, 1 + 2*count, -1);
#endif
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) _exit(125);
        for (int i = count - 1; i >= 0; --i) {
            struct shell_job j = jobs[i];
#ifdef __APPLE__
            if (watches[2 + 2*i].revents || watches[1 + 2*i].revents) {
                while (waitpid(j.pid, NULL, 0) < 0 && errno == EINTR) {}
                release_job(j);
                jobs[i] = jobs[--count];
            }
#else
            if (watches[2 + 2*i].revents) {
                retire(j);
                jobs[i] = jobs[--count];
            } else if (watches[1 + 2*i].revents) {
                unsigned char signo;
                ssize_t n = recv(j.channel, &signo, 1, MSG_DONTWAIT);
                if (n == 1 && (signo == SIGTERM || signo == SIGKILL)) stop_job(j, signo);
                else if (n >= 0 || (errno != EINTR && errno != EAGAIN)) {
                    retire(j);
                    jobs[i] = jobs[--count];
                }
            }
#endif
        }
        if (!watches[0].revents) continue;
        int fds[DESCRIPTORS];
        int terminal = take_slot(control, fds);
        if (terminal < 0) { accepting = 0; continue; }
#ifdef __APPLE__
        int life[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, life)) {
            for (int k = 0; k < DESCRIPTORS; ++k) close(fds[k]);
            continue;
        }
#endif
        pid_t child = fork();
        if (child == 0) {
#ifndef __APPLE__
            if (prctl(PR_SET_PDEATHSIG, SIGKILL)) _exit(125);
#endif
            if (getppid() != owner) _exit(125);
            for (int i = 0; i < count; ++i) release_job(jobs[i]);
#ifdef __APPLE__
            close(life[0]);
            pid_t worker = fork();
            if (worker == -1) _exit(125);
            if (worker > 0) {
                close(control);
                for (int i = 0; i < 3; ++i) close(fds[i]);
                if (!terminal) close(fds[4]);
                supervise(worker, fds[3], life[1], terminal ? fds[4] : -1);
            }
            close(life[1]);
#endif
            if (sigaction(SIGCHLD, &previous, NULL) || setsid() < 0 ||
                dup2(fds[0], control) < 0 || dup2(fds[1], STDOUT_FILENO) < 0 ||
                dup2(fds[2], STDERR_FILENO) < 0) _exit(125);
            for (int i = 0; i < DESCRIPTORS; ++i) close(fds[i]);
            dollar_dollar_pid = shell_pgrp = getpid();
            pipeline_pgrp = 0;
            set_ppid();
            seedrand();
            if (terminal && (dup2(STDOUT_FILENO, STDIN_FILENO) < 0 ||
                             ioctl(STDIN_FILENO, TIOCSCTTY, 0) < 0 ||
                             tcgetpgrp(STDIN_FILENO) != getpid())) _exit(125);
            if (send(control, "C", 1, MSG_NOSIGNAL) != 1) _exit(125);
#ifdef __APPLE__
            pid_t identity = getpid();
            if (send(control, &identity, sizeof identity, MSG_NOSIGNAL) != sizeof identity) _exit(125);
#endif
            return 0;
        }
#ifdef __APPLE__
        for (int k = 0; k < DESCRIPTORS; ++k) close(fds[k]);
        close(life[1]);
        if (child < 0) close(life[0]);
        else jobs[count++] = (struct shell_job){child, -1, life[0], -1};
#else
        for (int i = 0; i < 3; ++i) close(fds[i]);
        if (child < 0) { close(fds[3]); close(fds[4]); continue; }
        if (!terminal) close(fds[4]);
        struct shell_job j = {child, syscall(SYS_pidfd_open, child, 0), fds[3], terminal ? fds[4] : -1};
        if (j.pidfd < 0) retire(j);
        else jobs[count++] = j;
#endif
    }
    _exit(0);
}
static char *help[] = {"Prepare isolated Bash jobs for the worker.", NULL};
struct builtin pal_fork_slot_struct = {
    "pal_fork_slot", fork_slot, BUILTIN_ENABLED, help, "pal_fork_slot fd", NULL
};
