// Test the interpreter's own thread bookkeeping, before any exec.
#define _GNU_SOURCE 1
#include <unistd.h>
#include <stdio.h>
#include <pthread.h>
#include <time.h>
#include "config.h"
#include "builtins.h"
#include "shell.h"

static int probe(WORD_LIST *args) {
    (void)args;
    clockid_t clock;
    struct timespec value;
    if (pthread_getcpuclockid(pthread_self(), &clock)) return 1;
    // Linux dynamic per-thread CPU clock encoding.
    int read_status = clock_gettime(clock, &value);
    printf("%d %d %d %d\n", getpid(), gettid(), ~(clock >> 3), read_status);
    return read_status != 0;
}
static char *help[] = {"Inspect the current thread CPU clock for the lab.", NULL};
struct builtin pal_clock_probe_struct = {
    "pal_clock_probe", probe, BUILTIN_ENABLED, help, "pal_clock_probe", NULL
};

// Fixture only: simulate death after fork, before any child receipt.
static void fail_before_receipt(void) { _exit(91); }
static int arm_failure(WORD_LIST *args) {
    (void)args;
    return pthread_atfork(NULL, NULL, fail_before_receipt) != 0;
}
struct builtin pal_fail_child_struct = {
    "pal_fail_child", arm_failure, BUILTIN_ENABLED, help, "pal_fail_child", NULL
};
